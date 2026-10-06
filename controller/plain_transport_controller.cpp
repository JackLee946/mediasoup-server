/************************************************************************
* @Copyright: 2023-2024
* @FileName:
* @Description: Open source mediasoup C++ controller library
* @Version: 1.0.0
* @Author: Jackie Ou
* @CreateTime: 2023-10-30
*************************************************************************/

#include "plain_transport_controller.h"
#include "srv_logger.h"
#include "types.h"
#include "uuid.h"
#include "channel.h"
#include "message_builder.h"

namespace srv {

    PlainTransportController::PlainTransportController(const std::shared_ptr<PlainTransportConstructorOptions>& options)
    : AbstractTransportController(options)
    {
        SRV_LOGD("PlainTransportController()");
    }

    PlainTransportController::~PlainTransportController()
    {
        SRV_LOGD("~PlainTransportController()");
    }

    void PlainTransportController::init()
    {
        SRV_LOGD("init()");
        handleWorkerNotifications();
    }

    void PlainTransportController::destroy()
    {
        SRV_LOGD("destroy()");
    }

    void PlainTransportController::close()
    {
        if (_closed) {
            return;
        }

        SRV_LOGD("close()");
        
        transportData()->sctpState = "closed";

        AbstractTransportController::close();
    }

    void PlainTransportController::onRouterClosed()
    {
        if (_closed) {
            return;
        }

        SRV_LOGD("close()");
        
        transportData()->sctpState = "closed";

        AbstractTransportController::onRouterClosed();
    }

    std::shared_ptr<BaseTransportDump> PlainTransportController::dump()
    {
        SRV_LOGD("dump()");
        
        auto channel = _channel.lock();
        if (!channel) {
            return nullptr;
        }
        
        flatbuffers::FlatBufferBuilder builder;
        
        auto reqId = channel->genRequestId();
        
        auto reqData = MessageBuilder::createRequest(builder, reqId, _internal.transportId, FBS::Request::Method::TRANSPORT_DUMP);
        
        auto respData = channel->request(reqId, reqData);

        if (respData.empty()) {
            SRV_LOGE("dump() | empty response from worker");
            return nullptr;
        }

        auto message = FBS::Message::GetMessage(respData.data());
        if (!message) {
            SRV_LOGE("dump() | failed to parse response message");
            return nullptr;
        }

        auto response = message->data_as_Response();
        if (!response) {
            SRV_LOGE("dump() | response is not a Response message");
            return nullptr;
        }

        auto dumpResponse = response->body_as_PlainTransport_DumpResponse();
        if (!dumpResponse) {
            SRV_LOGE("dump() | invalid PlainTransport dump response body");
            return nullptr;
        }
        
        return parsePlainTransportDumpResponse(dumpResponse);
    }

    std::shared_ptr<BaseTransportStats> PlainTransportController::getStats()
    {
        SRV_LOGD("getStats()");
        
        auto channel = _channel.lock();
        if (!channel) {
            return nullptr;
        }
        
        flatbuffers::FlatBufferBuilder builder;
        
        auto reqId = channel->genRequestId();
        
        auto reqData = MessageBuilder::createRequest(builder, reqId, _internal.transportId, FBS::Request::Method::TRANSPORT_GET_STATS);
        
        auto respData = channel->request(reqId, reqData);

        if (respData.empty()) {
            SRV_LOGE("getStats() | empty response from worker");
            return nullptr;
        }

        auto message = FBS::Message::GetMessage(respData.data());
        if (!message) {
            SRV_LOGE("getStats() | failed to parse response message");
            return nullptr;
        }

        auto response = message->data_as_Response();
        if (!response) {
            SRV_LOGE("getStats() | response is not a Response message");
            return nullptr;
        }

        auto getStatsResponse = response->body_as_PlainTransport_GetStatsResponse();
        if (!getStatsResponse || !getStatsResponse->base()) {
            SRV_LOGE("getStats() | invalid PlainTransport getStats response body");
            return nullptr;
        }
        
        return parseGetStatsResponse(getStatsResponse);
    }

    void PlainTransportController::connect(const std::shared_ptr<ConnectParams>& params)
    {
        SRV_LOGD("connect()");
        
        assert(params);

        auto channel = _channel.lock();
        if (!channel) {
            return;
        }
        
        flatbuffers::FlatBufferBuilder builder;

        // worker 端校验：未启用 SRTP 的 transport 收到 srtpParameters 字段会抛
        // "invalid srtpParameters (SRTP not enabled)"；启用 SRTP 时缺失则抛
        // "missing srtpParameters (SRTP enabled)"。因此仅在调用方提供了
        // SRTP 参数（cryptoSuite 非空）时才序列化该字段，否则字段缺省。
        flatbuffers::Offset<FBS::SrtpParameters::SrtpParameters> srtpParametersOffset;
        if (!params->srtpParameters.cryptoSuite.empty()) {
            srtpParametersOffset = params->srtpParameters.serialize(builder);
        }

        auto reqOffset = FBS::PlainTransport::CreateConnectRequestDirect(builder,
                                                                         params->ip.c_str(),
                                                                         params->port,
                                                                         params->rtcpPort,
                                                                         srtpParametersOffset
                                                                         );
        
        auto reqId = channel->genRequestId();
        
        auto reqData = MessageBuilder::createRequest(builder, reqId, _internal.transportId, FBS::Request::Method::PLAINTRANSPORT_CONNECT, FBS::Request::Body::PlainTransport_ConnectRequest, reqOffset);
        
        auto respData = channel->request(reqId, reqData);

        if (respData.empty()) {
            SRV_LOGE("connect() | empty response from worker");
            return;
        }

        auto message = FBS::Message::GetMessage(respData.data());
        if (!message) {
            SRV_LOGE("connect() | failed to parse response message");
            return;
        }

        auto response = message->data_as_Response();
        if (!response) {
            SRV_LOGE("connect() | response is not a Response message");
            return;
        }

        auto connectResponse = response->body_as_PlainTransport_ConnectResponse();
        if (!connectResponse) {
            SRV_LOGE("connect() | invalid PlainTransport connect response body");
            return;
        }
        if (auto tuple = connectResponse->tuple()) {
            transportData()->tuple = *parseTuple(tuple);
        }
        if (auto rtcpTuple = connectResponse->rtcpTuple()) {
            transportData()->rtcpTuple = *parseTuple(rtcpTuple);
        }
        if (auto srtpParameters = connectResponse->srtpParameters()) {
            transportData()->srtpParameters = *parseSrtpParameters(srtpParameters);
        }
    }

    void PlainTransportController::handleWorkerNotifications()
    {
        SRV_LOGD("handleWorkerNotifications()");
        
        auto channel = _channel.lock();
        if (!channel) {
            return;
        }
        
        auto self = std::dynamic_pointer_cast<PlainTransportController>(AbstractTransportController::shared_from_this());
        channel->notificationSignal.connect(&PlainTransportController::onChannel, self);
    }

    void PlainTransportController::onChannel(const std::string& targetId, FBS::Notification::Event event, const std::vector<uint8_t>& data)
    {
        //SRV_LOGD("onChannel()");
        
        if (targetId != _internal.transportId) {
            return;
        }
        
        if (event == FBS::Notification::Event::PLAINTRANSPORT_TUPLE) {
            auto message = FBS::Message::GetMessage(data.data());
            auto notification = message->data_as_Notification();
            if (auto nf = notification->body_as_PlainTransport_TupleNotification()) {
                transportData()->tuple = *parseTuple(nf->tuple());
                this->tupleSignal(transportData()->tuple);
            }
        }
        else if (event == FBS::Notification::Event::PLAINTRANSPORT_RTCP_TUPLE) {
            auto message = FBS::Message::GetMessage(data.data());
            auto notification = message->data_as_Notification();
            if (auto nf = notification->body_as_PlainTransport_RtcpTupleNotification()) {
                transportData()->rtcpTuple = *parseTuple(nf->tuple());
                this->rtcpTupleSignal(transportData()->rtcpTuple);
            }
        }
        else if (event == FBS::Notification::Event::TRANSPORT_SCTP_STATE_CHANGE) {
            auto message = FBS::Message::GetMessage(data.data());
            auto notification = message->data_as_Notification();
            if (auto nf = notification->body_as_Transport_SctpStateChangeNotification()) {
                transportData()->sctpState = parseSctpState(nf->sctpState());
                this->sctpStateChangeSignal(transportData()->sctpState);
            }
        }
        else if (event == FBS::Notification::Event::TRANSPORT_TRACE) {
            auto message = FBS::Message::GetMessage(data.data());
            auto notification = message->data_as_Notification();
            if (auto nf = notification->body_as_Transport_TraceNotification()) {
                auto eventData = *parseTransportTraceEventData(nf);
                this->traceSignal(eventData);
            }
        }
        else {
            SRV_LOGD("ignoring unknown event %u", (uint8_t)event);
        }
    }
}

namespace srv
{
    std::shared_ptr<PlainTransportDump> parsePlainTransportDumpResponse(const FBS::PlainTransport::DumpResponse* binary)
    {
        auto dump = std::make_shared<PlainTransportDump>();
        
        if (!binary || !binary->base()) {
            SRV_LOGE("parsePlainTransportDumpResponse() | invalid dump response body");
            return dump;
        }
        
        auto baseDump = parseBaseTransportDump(binary->base());
        
        dump->id = baseDump->id;
        dump->direct = baseDump->direct;
        dump->producerIds = baseDump->producerIds;
        dump->consumerIds = baseDump->consumerIds;
        dump->mapSsrcConsumerId = baseDump->mapSsrcConsumerId;
        dump->mapRtxSsrcConsumerId = baseDump->mapRtxSsrcConsumerId;
        dump->recvRtpHeaderExtensions = baseDump->recvRtpHeaderExtensions;
        dump->rtpListener = baseDump->rtpListener;
        dump->maxMessageSize = baseDump->maxMessageSize;
        dump->dataProducerIds = baseDump->dataProducerIds;
        dump->dataConsumerIds = baseDump->dataConsumerIds;
        dump->sctpParameters = baseDump->sctpParameters;
        dump->sctpState = baseDump->sctpState;
        dump->sctpListener = baseDump->sctpListener;
        dump->traceEventTypes = baseDump->traceEventTypes;
        
        dump->rtcpMux = binary->rtcpMux();
        dump->comedia = binary->comedia();
        
        if (auto tuple = binary->tuple()) {
            dump->tuple = *parseTuple(tuple);
        }
        if (auto rtcpTuple = binary->rtcpTuple()) {
            dump->rtcpTuple = *parseTuple(rtcpTuple);
        }
        
        if (auto params = binary->srtpParameters()) {
            dump->srtpParameters = *parseSrtpParameters(params);
        }
        
        return dump;
    }

    std::shared_ptr<PlainTransportStat> parseGetStatsResponse(const FBS::PlainTransport::GetStatsResponse* binary)
    {
        auto stats = std::make_shared<PlainTransportStat>();
        
        auto baseStats = parseBaseTransportStats(binary->base());
        
        stats->transportId = baseStats->transportId;
        stats->timestamp = baseStats->timestamp;
        stats->sctpState = baseStats->sctpState;
        stats->bytesReceived = baseStats->bytesReceived;
        stats->recvBitrate = baseStats->recvBitrate;
        stats->bytesSent = baseStats->bytesSent;
        stats->sendBitrate = baseStats->sendBitrate;
        stats->rtpBytesReceived = baseStats->rtpBytesReceived;
        stats->rtpRecvBitrate = baseStats->rtpRecvBitrate;
        stats->rtpBytesSent = baseStats->rtpBytesSent;
        stats->rtpSendBitrate = baseStats->rtpSendBitrate;
        stats->rtxBytesReceived = baseStats->rtxBytesReceived;
        stats->rtxRecvBitrate = baseStats->rtxRecvBitrate;
        stats->rtxBytesSent = baseStats->rtxBytesSent;
        stats->rtxSendBitrate = baseStats->rtxSendBitrate;
        stats->probationBytesSent = baseStats->probationBytesSent;
        stats->probationSendBitrate = baseStats->probationSendBitrate;
        stats->availableOutgoingBitrate = baseStats->availableOutgoingBitrate;
        stats->availableIncomingBitrate = baseStats->availableIncomingBitrate;
        stats->maxIncomingBitrate = baseStats->maxIncomingBitrate;
        
        // TODO: type?
        stats->type = "";
        stats->rtcpMux = binary->rtcpMux();
        stats->comedia = binary->comedia();
        if (auto tuple = binary->tuple()) {
            stats->tuple = *parseTuple(tuple);
        }
        if (auto rtcpTuple = binary->rtcpTuple()) {
            stats->rtcpTuple = *parseTuple(rtcpTuple);
        }
        
        return stats;
    }

    flatbuffers::Offset<FBS::PlainTransport::ConnectRequest> createConnectRequest(flatbuffers::FlatBufferBuilder& builder,
                                                                                  const std::string& ip,
                                                                                  uint16_t port,
                                                                                  uint16_t rtcpPort,
                                                                                  const SrtpParameters& srtpParameters)
    {
        return FBS::PlainTransport::CreateConnectRequestDirect(builder,
                                                               ip.c_str(),
                                                               port,
                                                               rtcpPort,
                                                               srtpParameters.serialize(builder)
                                                               );
    }
}

namespace srv
{
    void to_json(nlohmann::json& j, const PlainTransportOptions& st)
    {
        j["listenInfo"] = st.listenInfo;
        j["port"] = st.port;
        j["rtcpMux"] = st.rtcpMux;
        j["comedia"] = st.comedia;

        j["enableSctp"] = st.enableSctp;
        j["numSctpStreams"] = st.numSctpStreams;
        j["maxSctpMessageSize"] = st.maxSctpMessageSize;
        j["sctpSendBufferSize"] = st.sctpSendBufferSize;

        j["enableSrtp"] = st.enableSrtp;
        j["srtpCryptoSuite"] = st.srtpCryptoSuite;
        j["appData"] = st.appData;
    }

    void from_json(const nlohmann::json& j, PlainTransportOptions& st)
    {
        if (j.contains("listenInfo")) {
            j.at("listenInfo").get_to(st.listenInfo);
        }
        if (j.contains("port")) {
            j.at("port").get_to(st.port);
        }
        if (j.contains("rtcpMux")) {
            j.at("rtcpMux").get_to(st.rtcpMux);
        }
        if (j.contains("comedia")) {
            j.at("comedia").get_to(st.comedia);
        }
        if (j.contains("enableSctp")) {
            j.at("enableSctp").get_to(st.enableSctp);
        }
        if (j.contains("numSctpStreams")) {
            j.at("numSctpStreams").get_to(st.numSctpStreams);
        }
        if (j.contains("maxSctpMessageSize")) {
            j.at("maxSctpMessageSize").get_to(st.maxSctpMessageSize);
        }
        if (j.contains("maxSctpMessageSize")) {
            j.at("maxSctpMessageSize").get_to(st.maxSctpMessageSize);
        }
        if (j.contains("enableSrtp")) {
            j.at("enableSrtp").get_to(st.enableSrtp);
        }
        if (j.contains("srtpCryptoSuite")) {
            j.at("srtpCryptoSuite").get_to(st.srtpCryptoSuite);
        }
        if (j.contains("appData")) {
            j.at("appData").get_to(st.appData);
        }
    }

}
