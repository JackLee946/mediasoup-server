# Live Captions (Meet / Teams style)

Server-side streaming ASR + caption broadcast for mediasoup-server + MeetX.

## Architecture

```
audio Producer → PlainTransport (pipe) → SDP
                                      ↓
                         caption_asr_worker.py
                         (ffmpeg → PCM → FunASR WS | sherpa-onnx | mock)
                                      ↓
                         SFU notify("caption") → subscribers
                                      ↓
                         MeetX subtitle bar
```

## Build (VS)

1. Regenerate / build `sfu` as usual (`genvs2019.bat` or existing `vc2019` solution).
2. `caption_session.cpp` is linked into `sfu`.
3. Copy / keep `tools/caption_asr_worker.py` next to the binary or set `CAPTION_WORKER`.

## Quick demo (no FunASR)

Default is **mock mode** (`CAPTION_MOCK=1`) so you can verify UI without GPU:

```bat
set CAPTION_MOCK=1
set CAPTION_PYTHON=python
set CAPTION_WORKER=E:\git\mediasoup-server\tools\caption_asr_worker.py
sfu.exe
```

In MeetX, open a meeting and click **字幕**. You should see rotating zh/en sample lines.

## Real FunASR (zh + en)

1. Install and start FunASR runtime (WebSocket, often port `10095`).
2. `pip install websockets` (and FunASR per upstream docs).
3. Ensure `ffmpeg` is on PATH.
4. Run SFU with:

```bat
set CAPTION_MOCK=0
set CAPTION_ASR_URL=ws://127.0.0.1:10095/
set CAPTION_FFMPEG=ffmpeg
set CAPTION_WORKER=E:\git\mediasoup-server\tools\caption_asr_worker.py
sfu.exe
```

Language is chosen by the client `enableCaptions` request: `zh` | `en` | `auto`.

## sherpa-onnx engine (zh + en, no server, recommended on CPU-only machines)

No FunASR server needed; the worker runs sherpa-onnx in-process.
Benchmark on i5-8265U (2 threads): zh RTF ≈ 0.14, en ≈ 0.20, 2 concurrent
speakers ≈ 0.33. Model load ≈ 3 s. Adds punctuation for Chinese text.

Setup (one-time):

```bat
uv venv --python 3.12 E:\git\sherpa-local\.venv
uv pip install --python E:\git\sherpa-local\.venv\Scripts\python.exe sherpa-onnx numpy
:: models under E:\git\sherpa-local\models:
::   zh-en-zipformer          (streaming zipformer bilingual, int8)
::   punctuation-zh-en        (ct-transformer, adds Chinese punctuation)
```

Run SFU with:

```bat
set CAPTION_MOCK=0
set CAPTION_ENGINE=sherpa
set CAPTION_PYTHON=E:\git\sherpa-local\.venv\Scripts\python.exe
set CAPTION_WORKER=E:\git\mediasoup-server\tools\caption_asr_worker.py
set CAPTION_FFMPEG=ffmpeg
set CAPTION_SHERPA_MODEL=E:\git\sherpa-local\models\zh-en-zipformer
set CAPTION_SHERPA_PUNCT=E:\git\sherpa-local\models\punctuation-zh-en
set CAPTION_NUM_THREADS=2
sfu.exe
```

Or just run `E:\git\sherpa-local\use_sherpa.bat` first (sets all of the above).

Notes:

- `CAPTION_ENGINE` defaults to `funasr`; `sherpa` falls back to `funasr`
  if the model files are missing.
- Endpoint (VAD) detection splits sentences: partials while speaking,
  a punctuated `isFinal` line at each sentence end.
- English text is left unpunctuated (the ct-transformer model uses
  full-width punctuation, which looks wrong in English).

## Signaling

Client → server:

- `enableCaptions` `{ "lang": "zh"|"en"|"auto" }`
- `disableCaptions` `{}`
- `setCaptionLanguage` `{ "lang": "..." }`

Server → client (subscribers only):

```json
{
  "notification": true,
  "method": "caption",
  "data": {
    "peerId": "user_1",
    "displayName": "Alice",
    "text": "Hello everyone",
    "isFinal": false,
    "lang": "en"
  }
}
```
