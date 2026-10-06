#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
caption_asr_worker.py — out-of-process ASR bridge for mediasoup-server CaptionSession.

stdin  : JSON lines  {cmd: config|add|remove|setLang|quit, ...}
stdout : JSON lines  {peerId, displayName, text, isFinal, lang}

Modes:
  --mock       Demo captions without any ASR (default for easy VS bring-up)
  --engine funasr   FunASR WebSocket (ws://host:10095) + ffmpeg RTP→PCM
  --engine sherpa  sherpa-onnx in-process streaming (zh-en zipformer), no server needed

Env (also passed by C++ via argv):
  CAPTION_ASR_URL, CAPTION_FFMPEG, CAPTION_MOCK, CAPTION_ENGINE,
  CAPTION_SHERPA_MODEL, CAPTION_SHERPA_PUNCT, CAPTION_NUM_THREADS
"""

from __future__ import annotations

import argparse
import array
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from typing import Dict, Optional


def log(msg: str) -> None:
    sys.stderr.write(f"[caption_asr_worker] {msg}\n")
    sys.stderr.flush()


def has_cjk(text: str) -> bool:
    return any("\u2e80" <= c <= "\u9fff" or "\u3000" <= c <= "\u303f" for c in text)


# 纯标点/空白（无任何实际文字）——识别噪声段时 SenseVoice 常输出孤立句号
_PUNCT_ONLY_RE = re.compile(r"^[\s。，、！？!?,.．·…—\-~～]+$")


def sanitize_caption(text: str) -> str:
    """清洗识别文本：压缩连续句号、剥掉首部标点、丢弃纯标点噪声输出。"""
    if not text:
        return ""
    text = re.sub(r"。{2,}", "。", text)
    text = re.sub(r"^[\s。，、,]+", "", text).strip()
    if not text or _PUNCT_ONLY_RE.match(text):
        return ""
    return text


class SherpaEngine:
    """Shared sherpa-onnx streaming recognizer + optional punctuation model.

    One instance per worker process; all StreamSession threads reuse it
    (onnxruntime session run is thread-safe, one stream per speaker).
    """

    def __init__(self, model_dir: str, punct_dir: str, num_threads: int):
        import sherpa_onnx  # type: ignore

        self._sherpa = sherpa_onnx
        self.rec = sherpa_onnx.OnlineRecognizer.from_transducer(
            tokens=os.path.join(model_dir, "tokens.txt"),
            encoder=os.path.join(model_dir, "encoder-epoch-99-avg-1.int8.onnx"),
            decoder=os.path.join(model_dir, "decoder-epoch-99-avg-1.onnx"),
            joiner=os.path.join(model_dir, "joiner-epoch-99-avg-1.int8.onnx"),
            num_threads=num_threads,
            sample_rate=16000,
            feature_dim=80,
            decoding_method="greedy_search",
            model_type="zipformer",
            enable_endpoint_detection=True,
            rule2_min_trailing_silence=1.2,
            rule3_min_utterance_length=20.0,
        )
        self.punct = None
        punct_model = os.path.join(punct_dir, "model.onnx")
        if punct_dir and os.path.isfile(punct_model):
            try:
                self.punct = sherpa_onnx.OfflinePunctuation(
                    sherpa_onnx.OfflinePunctuationConfig(
                        model=sherpa_onnx.OfflinePunctuationModelConfig(
                            ct_transformer=punct_model,
                            num_threads=1,
                        )
                    )
                )
            except Exception as e:
                log(f"punctuation model load failed ({e}); captions will have no punctuation")
        log(f"sherpa engine ready threads={num_threads} punct={self.punct is not None}")

    def punctuate(self, text: str) -> str:
        if not text or not self.punct or not has_cjk(text):
            return text
        try:
            return self.punct.add_punctuation(text)
        except Exception:
            return text


class SenseVoiceEngine:
    """sherpa-onnx SenseVoice（非流式）：切片整段识别，准确率优先。

    One instance per worker process; OfflineRecognizer.decode is serialized
    by the capture loop, so no extra locking is needed.
    """

    def __init__(self, model_dir: str, punct_dir: str, num_threads: int):
        import sherpa_onnx  # type: ignore

        self._sherpa = sherpa_onnx
        model = os.path.join(model_dir, "model.int8.onnx")
        if not os.path.isfile(model):
            model = os.path.join(model_dir, "model.onnx")
        tokens = os.path.join(model_dir, "tokens.txt")
        if not (os.path.isfile(model) and os.path.isfile(tokens)):
            raise FileNotFoundError(f"sensevoice model not found under {model_dir}")
        self.rec = sherpa_onnx.OfflineRecognizer.from_sense_voice(
            model=model,
            tokens=tokens,
            num_threads=num_threads,
            use_itn=True,
        )
        self.punct = None
        punct_model = os.path.join(punct_dir, "model.onnx")
        if punct_dir and os.path.isfile(punct_model):
            try:
                self.punct = sherpa_onnx.OfflinePunctuation(
                    sherpa_onnx.OfflinePunctuationConfig(
                        model=sherpa_onnx.OfflinePunctuationModelConfig(
                            ct_transformer=punct_model,
                            num_threads=1,
                        )
                    )
                )
            except Exception as e:
                log(f"punctuation model load failed ({e}); captions will have no punctuation")
        log(f"sensevoice engine ready threads={num_threads} punct={self.punct is not None}")

    def punctuate(self, text: str) -> str:
        if not text or not self.punct or not has_cjk(text):
            return text
        try:
            return self.punct.add_punctuation(text)
        except Exception:
            return text


class StreamSession:
    def __init__(self, peer_id: str, display_name: str, sdp_path: str,
                 lang: str, ffmpeg: str, asr_url: str, mock: bool,
                 engine: str = "funasr", sherpa: Optional[SherpaEngine] = None,
                 sensevoice: Optional["SenseVoiceEngine"] = None):
        self.peer_id = peer_id
        self.display_name = display_name
        self.sdp_path = sdp_path
        self.lang = lang
        self.ffmpeg = ffmpeg
        self.asr_url = asr_url
        self.mock = mock
        self.engine = engine
        self.sherpa = sherpa
        self.sensevoice = sensevoice
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._ffmpeg: Optional[subprocess.Popen] = None
        self._av_container = None

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, name=f"asr-{self.peer_id}", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._av_container is not None:
            try:
                self._av_container.close()  # 打断阻塞中的 decode 循环
            except Exception:
                pass
        if self._ffmpeg and self._ffmpeg.poll() is None:
            try:
                self._ffmpeg.terminate()
            except Exception:
                pass
        if self._thread:
            self._thread.join(timeout=2.0)

    def set_lang(self, lang: str) -> None:
        self.lang = lang

    def _emit(self, text: str, is_final: bool) -> None:
        line = {
            "peerId": self.peer_id,
            "displayName": self.display_name,
            "text": text,
            "isFinal": bool(is_final),
            "lang": self.lang if self.lang != "auto" else "zh",
        }
        sys.stdout.write(json.dumps(line, ensure_ascii=False) + "\n")
        sys.stdout.flush()

    def _udp_selftest(self) -> None:
        """进程内 UDP 自发自收诊断：区分'进程收包被禁'与'跨进程投递问题'。"""
        try:
            import socket
            port = 42998
            r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            r.bind(("0.0.0.0", port))
            r.settimeout(0.05)
            w = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            n = 0
            for _ in range(20):
                w.sendto(b"PING", ("127.0.0.1", port))
                time.sleep(0.03)
                try:
                    while True:
                        r.recvfrom(1024)
                        n += 1
                except socket.timeout:
                    pass
            log(f"udp selftest recv={n}/20")
        except Exception as e:
            log(f"udp selftest error: {e}")

    def _spawn_ffmpeg(self) -> bool:
        """ffmpeg: RTP (from SDP) → raw PCM s16le 16k mono on stdout."""
        cmd = [
            self.ffmpeg,
            "-hide_banner", "-loglevel", "info",
            "-protocol_whitelist", "file,udp,rtp",
            "-i", self.sdp_path,
            "-f", "s16le",
            "-acodec", "pcm_s16le",
            "-ac", "1",
            "-ar", "16000",
            "pipe:1",
        ]
        try:
            # stderr 落文件：PIPE 无人读取会阻塞 ffmpeg，DEVNULL 会丢失诊断信息
            self._ffmpeg_log = open(os.path.join(tempfile.gettempdir(), "caption_ffmpeg.log"), "w", encoding="utf-8")
            self._ffmpeg = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=self._ffmpeg_log)
            log(f"ffmpeg spawned pid={self._ffmpeg.pid}")
            return True
        except Exception as e:
            log(f"ffmpeg failed: {e}; mock fallback")
            return False

    def _run(self) -> None:
        if self.mock:
            self._run_mock()
        elif self.engine == "sensevoice" and self.sensevoice is not None:
            self._run_sensevoice()
        elif self.engine == "sherpa" and self.sherpa is not None:
            self._run_sherpa()
        else:
            self._run_funasr()

    def _run_mock(self) -> None:
        # Emit alternating zh/en sample lines so MeetX UI can be verified end-to-end.
        samples_zh = [
            "大家好，我正在开会",
            "请看一下共享屏幕",
            "我们下周一对一下进度",
        ]
        samples_en = [
            "Hello everyone, I am in the meeting",
            "Please take a look at the shared screen",
            "Let's sync on progress next Monday",
        ]
        i = 0
        while not self._stop.is_set():
            use_en = self.lang == "en" or (self.lang == "auto" and (i % 2 == 1))
            samples = samples_en if use_en else samples_zh
            text = samples[i % len(samples)]
            # partial then final
            self.lang = "en" if use_en else "zh"
            self._emit(text[: max(1, len(text) // 2)], False)
            time.sleep(0.8)
            if self._stop.is_set():
                break
            self._emit(text, True)
            i += 1
            time.sleep(2.5)

    def _run_funasr(self) -> None:
        try:
            import asyncio
            import websockets  # type: ignore
        except Exception as e:
            log(f"FunASR deps missing ({e}); falling back to mock for peer={self.peer_id}")
            self._run_mock()
            return

        if not self._spawn_ffmpeg():
            self._run_mock()
            return

        async def asr_loop() -> None:
            assert self._ffmpeg and self._ffmpeg.stdout
            try:
                async with websockets.connect(
                    self.asr_url,
                    max_size=10_000_000,
                    subprotocols=["binary"],
                ) as ws:
                    # FunASR online protocol (2pass / online). Keep it minimal.
                    await ws.send(json.dumps({
                        "mode": "2pass",
                        "chunk_size": [5, 10, 5],
                        "wav_name": self.peer_id,
                        "is_speaking": True,
                        "chunk_interval": 10,
                        "itn": True,
                    }))
                    reader_done = asyncio.Event()

                    async def pump_audio() -> None:
                        while not self._stop.is_set():
                            data = self._ffmpeg.stdout.read(3200)  # 100ms @16k mono s16
                            if not data:
                                break
                            await ws.send(data)
                            await asyncio.sleep(0.02)
                        try:
                            await ws.send(json.dumps({"is_speaking": False}))
                        except Exception:
                            pass
                        reader_done.set()

                    async def pump_results() -> None:
                        while not self._stop.is_set():
                            try:
                                msg = await asyncio.wait_for(ws.recv(), timeout=0.5)
                            except asyncio.TimeoutError:
                                if reader_done.is_set():
                                    break
                                continue
                            except Exception:
                                break
                            try:
                                if isinstance(msg, bytes):
                                    continue
                                j = json.loads(msg)
                                text = j.get("text") or j.get("offline_text") or ""
                                if not text:
                                    continue
                                mode = j.get("mode", "")
                                is_final = mode in ("2pass-offline", "offline") or bool(j.get("is_final"))
                                self._emit(text, is_final)
                            except Exception:
                                continue

                    await asyncio.gather(pump_audio(), pump_results())
            except Exception as e:
                log(f"FunASR ws error peer={self.peer_id}: {e}")

        try:
            asyncio.run(asr_loop())
        except Exception as e:
            log(f"asr_loop failed: {e}")

    def _run_sensevoice(self) -> None:
        """SenseVoice + 能量 VAD 切分：PyAV 进程内收 RTP，说话停顿处切片识别。

        固定间隔切片会把跨边界的句子拦腰截断（半句识别差甚至为空→字幕丢失）。
        这里用 RMS 能量检测：有声后进入"说话中"，静音 ≥0.55s 视为句子结束，
        在停顿处识别；连续说话 ≥6s 强制切；纯静音直接丢弃。
        """
        import math

        assert self.sensevoice is not None
        self._udp_selftest()
        import av  # PyAV

        rec = self.sensevoice.rec
        try:
            container = av.open(
                self.sdp_path,
                format="sdp",
                options={
                    "protocol_whitelist": "file,udp,rtp",
                    "fflags": "nobuffer",
                    "flags": "low_delay",
                },
            )
        except Exception as e:
            log(f"av.open failed: {e}; mock fallback")
            self._run_mock()
            return
        self._av_container = container
        resampler = av.AudioResampler(format="s16", layout="mono", rate=16000)
        astream = container.streams.audio[0]

        SLICE_MAX = 6.0        # 连续说话的最长切片
        SILENCE_CUT = 0.40     # 说话结束的静音判定（越小出字越快，越小越易误切）
        MIN_SPEECH = 0.20      # 有效语音最短时长（短于此丢弃）
        RMS_THR = 0.008        # 有声/静音能量阈值
        MAX_IDLE_DROP = 1.0    # 无语音持续超过此值丢弃缓冲

        # 识别独立线程：解码循环持续采集，识别在后台并行，避免 decode 停顿积压
        import queue as _queue
        rec_q: "_queue.Queue" = _queue.Queue(maxsize=8)

        def recognizer_worker() -> None:
            while True:
                item = rec_q.get()
                if item is None:
                    return
                try:
                    stream = rec.create_stream()
                    stream.accept_waveform(16000, item)
                    rec.decode_stream(stream)
                    text = sanitize_caption(stream.result.text or "")
                    if text:
                        out = sanitize_caption(self.sensevoice.punctuate(text))
                        if out:
                            self._emit(out, True)
                except Exception as e:
                    log(f"sensevoice decode error: {e}")

        rec_thread = threading.Thread(target=recognizer_worker, name="sensevoice-rec", daemon=True)
        rec_thread.start()

        def submit_slice() -> None:
            nonlocal buf
            if len(buf) < 1600:  # <0.1s
                buf = array.array("h")
                return
            samples = [s / 32768.0 for s in buf]
            buf = array.array("h")
            try:
                rec_q.put_nowait(samples)
            except _queue.Full:
                log("sensevoice rec queue full; dropping slice")

        buf = array.array("h")
        elapsed = 0.0
        speech_secs = 0.0
        silence_secs = 0.0
        has_speech = False

        log("sensevoice capture loop start")
        try:
            for frame in container.decode(astream):
                if self._stop.is_set():
                    break
                dur = frame.samples / float(frame.sample_rate or 16000)
                rms = 0.0
                for pf in resampler.resample(frame):
                    data = bytes(pf.planes[0])
                    if len(data) < 2:
                        continue
                    if len(data) % 2:
                        data = data[:-1]
                    chunk = array.array("h", data)
                    rms = math.sqrt(sum(s * s for s in chunk) / len(chunk)) / 32768.0
                    buf.extend(chunk)
                elapsed += dur
                if rms > RMS_THR:
                    speech_secs += dur
                    silence_secs = 0.0
                    has_speech = True
                else:
                    silence_secs += dur

                if not has_speech:
                    if elapsed >= MAX_IDLE_DROP:
                        buf = array.array("h")
                        elapsed = 0.0
                    continue
                # 说话结束：静音处切（句子完整）
                if silence_secs >= SILENCE_CUT:
                    if speech_secs >= MIN_SPEECH:
                        submit_slice()
                    else:
                        buf = array.array("h")
                    elapsed = 0.0
                    speech_secs = 0.0
                    silence_secs = 0.0
                    has_speech = False
                # 连续说话过长：强制切
                elif elapsed >= SLICE_MAX:
                    submit_slice()
                    elapsed = 0.0
                    speech_secs = 0.0
                    silence_secs = 0.0
                    has_speech = False
        except Exception as e:
            if not self._stop.is_set():
                log(f"sensevoice loop error: {e}")
        finally:
            try:
                container.close()
            except Exception:
                pass
        # 收尾：识别缓冲里剩余的话
        if not self._stop.is_set() and has_speech:
            submit_slice()
        rec_q.put(None)
        rec_thread.join(timeout=6)
        log("sensevoice capture loop exit")

    def _run_sherpa(self) -> None:
        """sherpa-onnx in-process streaming: PyAV 进程内收 RTP → PCM → recognizer.

        不再使用 ffmpeg 子进程：实测 sfu spawn 链下的 ffmpeg 收不到 loopback
        UDP（同端口树外进程正常、worker 进程自身收包自检 20/20 正常），改由
        本进程经 PyAV(libavformat) 直接 bind SDP 端口收 RTP 并解码 opus。
        """
        assert self.sherpa is not None
        self._udp_selftest()
        import av  # PyAV

        rec = self.sherpa.rec
        try:
            container = av.open(
                self.sdp_path,
                format="sdp",
                options={
                    "protocol_whitelist": "file,udp,rtp",
                    "fflags": "nobuffer",
                    "flags": "low_delay",
                },
            )
        except Exception as e:
            log(f"av.open failed: {e}; mock fallback")
            self._run_mock()
            return
        self._av_container = container
        resampler = av.AudioResampler(format="s16", layout="mono", rate=16000)
        astream = container.streams.audio[0]
        stream = rec.create_stream()
        last_partial = ""
        log("av capture loop start")
        try:
            for frame in container.decode(astream):
                if self._stop.is_set():
                    break
                for pf in resampler.resample(frame):
                    data = bytes(pf.planes[0])
                    if len(data) < 2:
                        continue
                    if len(data) % 2:
                        data = data[:-1]
                    samples = [s / 32768.0 for s in array.array("h", data)]
                    stream.accept_waveform(16000, samples)
                    while rec.is_ready(stream):
                        rec.decode_stream(stream)
                    text = sanitize_caption(rec.get_result(stream) or "")
                    if text and text != last_partial:
                        last_partial = text
                        self._emit(self.sherpa.punctuate(text), False)
                    if rec.is_endpoint(stream):
                        if text:
                            self._emit(self.sherpa.punctuate(text), True)
                        rec.reset(stream)  # start a fresh segment after each endpoint
                        last_partial = ""
        except Exception as e:
            if not self._stop.is_set():
                log(f"av decode loop error: {e}")
        finally:
            try:
                container.close()
            except Exception:
                pass
        # flush whatever is left when the audio ends
        text = sanitize_caption(rec.get_result(stream) or "")
        if text:
            self._emit(self.sherpa.punctuate(text), True)
        log("av capture loop exit")


class Worker:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.lang = args.lang
        self.mock = args.mock or os.environ.get("CAPTION_MOCK", "") in ("1", "true", "TRUE")
        self.ffmpeg = args.ffmpeg
        self.asr_url = args.asr_url
        self.engine = args.engine or os.environ.get("CAPTION_ENGINE", "funasr")
        self.model_dir = args.sherpa_model
        self.punct_dir = args.sherpa_punct
        self.num_threads = args.num_threads
        self.sensevoice_dir = args.sensevoice_model
        self.streams: Dict[str, StreamSession] = {}
        self._sherpa: Optional[SherpaEngine] = None
        self._sensevoice: Optional[SenseVoiceEngine] = None

    def get_sherpa(self) -> Optional[SherpaEngine]:
        if self._sherpa is None:
            try:
                self._sherpa = SherpaEngine(self.model_dir, self.punct_dir, self.num_threads)
            except Exception as e:
                log(f"sherpa init failed ({e}); falling back to funasr")
                self.engine = "funasr"
                return None
        return self._sherpa

    def get_sensevoice(self) -> Optional[SenseVoiceEngine]:
        if self._sensevoice is None:
            try:
                self._sensevoice = SenseVoiceEngine(self.sensevoice_dir, self.punct_dir, self.num_threads)
            except Exception as e:
                log(f"sensevoice init failed ({e}); falling back to sherpa")
                self.engine = "sherpa"
                return self.get_sherpa()
        return self._sensevoice

    def handle(self, msg: dict) -> None:
        cmd = msg.get("cmd")
        if cmd == "config":
            self.lang = msg.get("lang", self.lang)
            self.asr_url = msg.get("asrUrl", self.asr_url)
            self.ffmpeg = msg.get("ffmpeg", self.ffmpeg)
            if "mock" in msg:
                self.mock = bool(msg["mock"])
            if msg.get("engine"):
                self.engine = msg["engine"]
            log(f"config lang={self.lang} mock={self.mock} engine={self.engine} asr={self.asr_url}")
        elif cmd == "setLang":
            self.lang = msg.get("lang", self.lang)
            for s in self.streams.values():
                s.set_lang(self.lang)
            log(f"setLang {self.lang}")
        elif cmd == "add":
            peer_id = msg.get("peerId") or ""
            if not peer_id:
                return
            self.remove(peer_id)
            sherpa = self.get_sherpa() if (self.engine == "sherpa" and not self.mock) else None
            sensevoice = self.get_sensevoice() if (self.engine == "sensevoice" and not self.mock) else None
            s = StreamSession(
                peer_id=peer_id,
                display_name=msg.get("displayName") or peer_id,
                sdp_path=msg.get("sdpPath") or "",
                lang=self.lang,
                ffmpeg=self.ffmpeg,
                asr_url=self.asr_url,
                mock=self.mock or not msg.get("sdpPath"),
                engine=self.engine,
                sherpa=sherpa,
                sensevoice=sensevoice,
            )
            self.streams[peer_id] = s
            s.start()
            log(f"add peer={peer_id} mock={s.mock} engine={self.engine}")
        elif cmd == "remove":
            self.remove(msg.get("peerId") or "")
        elif cmd == "quit":
            raise SystemExit(0)

    def remove(self, peer_id: str) -> None:
        s = self.streams.pop(peer_id, None)
        if s:
            s.stop()
            log(f"remove peer={peer_id}")

    def run(self) -> None:
        log(f"ready room={self.args.room} lang={self.lang} mock={self.mock}")
        for line in sys.stdin:
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
            except Exception as e:
                log(f"bad json: {e}")
                continue
            try:
                self.handle(msg)
            except SystemExit:
                break
            except Exception as e:
                log(f"handle error: {e}")
        for peer_id in list(self.streams.keys()):
            self.remove(peer_id)
        log("exit")


def main() -> None:
    # 管道模式下 Python 默认用系统 locale（如 GBK/cp936）编解码 stdio，
    # 而 sfu 端按 UTF-8 收发 JSON，中文字符会变成非法字节序列导致
    # json 解析失败、字幕被静默丢弃。这里强制 stdio 使用 UTF-8。
    try:
        sys.stdin.reconfigure(encoding="utf-8")   # type: ignore[union-attr]
        sys.stdout.reconfigure(encoding="utf-8")  # type: ignore[union-attr]
        sys.stderr.reconfigure(encoding="utf-8")  # type: ignore[union-attr]
    except Exception:
        pass
    p = argparse.ArgumentParser()
    p.add_argument("--asr-url", default=os.environ.get("CAPTION_ASR_URL", "ws://127.0.0.1:10095/"))
    p.add_argument("--ffmpeg", default=os.environ.get("CAPTION_FFMPEG", "ffmpeg"))
    p.add_argument("--engine", default=os.environ.get("CAPTION_ENGINE", "funasr"),
                   choices=["funasr", "sherpa", "sensevoice"])
    p.add_argument("--sherpa-model", default=os.environ.get(
        "CAPTION_SHERPA_MODEL", r"E:\git\sherpa-local\models\zh-en-zipformer"))
    p.add_argument("--sensevoice-model", default=os.environ.get(
        "CAPTION_SENSEVOICE_MODEL", r"E:\git\sherpa-local\models\sensevoice"))
    p.add_argument("--sherpa-punct", default=os.environ.get(
        "CAPTION_SHERPA_PUNCT", r"E:\git\sherpa-local\models\punctuation-zh-en"))
    p.add_argument("--num-threads", type=int,
                   default=int(os.environ.get("CAPTION_NUM_THREADS", "4")))
    p.add_argument("--lang", default="zh", choices=["zh", "en", "auto"])
    p.add_argument("--room", default="")
    p.add_argument("--mock", action="store_true")
    args = p.parse_args()
    Worker(args).run()


if __name__ == "__main__":
    main()
