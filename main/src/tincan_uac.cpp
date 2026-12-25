#include "tincan_uac.hpp"
#include "poc_config.h"
#include "g711.h"
#include "rtp.h"

#include <lwip/sockets.h>
#include <lwip/inet.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include <cstdio>
#include <cstring>
#include <cerrno>

// Vendored pocket-dial SIP layer (MIT, ported from tincan/components/sip_core)
// -- used to PARSE requests/responses + SDP. See sip_core/CMakeLists.txt.
#include "SipMessageFactory.hpp"
#include "SipSdpMessage.hpp"
#include "SipMessageTypes.h"
#include "IDGen.hpp"

static const char *TAG = "tincan_uac";

// ── helpers (ported from tincan's sip_uac.cpp) ──────────────────────────────
static int statusCode(std::string_view type)
{
    if (type.rfind("SIP/2.0 ", 0) != 0) return -1;
    int code = 0;
    for (size_t i = 8; i < type.size() && type[i] >= '0' && type[i] <= '9'; ++i)
        code = code * 10 + (type[i] - '0');
    return code;
}

static std::string extractParam(std::string_view header, const char *key)
{
    size_t p = header.find(key);
    if (p == std::string_view::npos) return {};
    p += std::strlen(key);
    size_t e = p;
    while (e < header.size() && header[e] != ';' && header[e] != '>' &&
           header[e] != '\r' && header[e] != '\n' && header[e] != ' ')
        ++e;
    return std::string(header.substr(p, e - p));
}

static std::string ipFromConnection(std::string_view conn)
{
    size_t sp = conn.rfind(' ');
    return (sp == std::string_view::npos) ? std::string(conn)
                                          : std::string(conn.substr(sp + 1));
}

static std::string randBranch() { return "z9hG4bK" + IDGen::GenerateID(10); }

// SipMessage's getters (getVia/getFrom/getTo/getCallID/getCSeq) return the
// RAW header line including the field name ("Call-ID: 9f8e...@host"), not
// just the value. Strips the "Field-Name: " prefix to get the bare value,
// needed anywhere we're reusing a captured value to build a fresh request
// (as opposed to echoing a captured line verbatim in a UAS response, where
// the prefix is wanted).
static std::string headerValue(std::string_view line)
{
    size_t p = line.find(':');
    if (p == std::string_view::npos) return std::string(line);
    p++;
    while (p < line.size() && line[p] == ' ') p++;
    return std::string(line.substr(p));
}

// The quoted display name out of a From/To header (`From: "Alice" <sip:...>`),
// or empty if there isn't one.
//
// Needed because drawbridge's inbound anchor fork addresses each leg to the
// target's OWN extension and carries the real PSTN caller only in the display
// name (RequestsHandler::buildInboundInviteFork). getFromNumber() parses the
// URI user part, so on that path it returns our own DN -- the incoming-call
// screen would name us as the caller. See #48.
static std::string displayName(std::string_view header)
{
    size_t q1 = header.find('"');
    if (q1 == std::string_view::npos) return {};
    size_t q2 = header.find('"', q1 + 1);
    if (q2 == std::string_view::npos || q2 == q1 + 1) return {};
    return std::string(header.substr(q1 + 1, q2 - q1 - 1));
}

// ── ctor/dtor ────────────────────────────────────────────────────────────--
TincanUac::TincanUac() {}
TincanUac::~TincanUac()
{
    if (_sipSock >= 0) close(_sipSock);
    if (_rtpSock >= 0) close(_rtpSock);
}

bool TincanUac::init(const std::string &localIp, int localSipPort, int localRtpPort,
                      const std::string &serverIp, int serverPort,
                      const std::string &selfExt)
{
    _localIp = localIp;
    _localSipPort = localSipPort;
    _localRtpPort = localRtpPort;
    _serverIp = serverIp;
    _serverPort = serverPort;
    _selfExt = selfExt;
    return openSipSocket() && openRtpSocket();
}

bool TincanUac::setCredentials(const std::string &authUser, const std::string &secret)
{
    if (_auth.setCredentials(authUser.empty() ? _selfExt.c_str() : authUser.c_str(),
                             secret.c_str())) return true;
    ESP_LOGE(TAG, "SIP credentials unusable (too long, or a quote in the user name)");
    return false;
}

bool TincanUac::openSipSocket()
{
    if (_sipSock >= 0) return true;
    _sipSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (_sipSock < 0) { ESP_LOGE(TAG, "SIP socket() failed"); return false; }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(_localSipPort);
    if (bind(_sipSock, (sockaddr *)&local, sizeof(local)) != 0) {
        ESP_LOGE(TAG, "SIP bind() failed");
        return false;
    }

    struct timeval tv = { .tv_sec = 0, .tv_usec = 500 * 1000 }; // 500 ms poll for blocking calls
    setsockopt(_sipSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
}

bool TincanUac::openRtpSocket()
{
    if (_rtpSock >= 0) return true;
    _rtpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (_rtpSock < 0) { ESP_LOGE(TAG, "RTP socket() failed"); return false; }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(_localRtpPort);
    if (bind(_rtpSock, (sockaddr *)&local, sizeof(local)) != 0) {
        ESP_LOGE(TAG, "RTP bind() failed");
        return false;
    }
    return true;
}

// Learn the far end's RTP endpoint from a message's SDP, if it has any.
// Returns true only when a usable endpoint was found, so callers can tell
// "no offer yet" apart from "offer parsed".
//
// That distinction is the whole of #48. An offer does not have to arrive in
// the INVITE: drawbridge's inbound ring-all forks a DELAYED-OFFER INVITE with
// no SDP at all (it can't advertise a bridge port before the bridge binds),
// takes our offer from the 200 OK, and sends its answer in the ACK. Publishing
// an unset endpoint there aims RTP at 255.255.255.255:0, which is silent in
// the send direction only -- so the call looks established and the far end
// hears nothing.
bool TincanUac::learnRemoteMedia(SipMessage *msg)
{
    if (!msg->hasSdp()) return false;
    auto *sdp = static_cast<SipSdpMessage *>(msg);
    int port = sdp->getRtpPort();
    std::string ip = ipFromConnection(sdp->getConnectionInformation());
    if (port <= 0 || ip.empty()) return false;
    _remoteRtpPort = port;
    _remoteRtpIp = std::move(ip);
    return true;
}

// Publish the negotiated RTP endpoint for the audio task. Order matters:
// fill the POD fields FIRST, then arm the flag with release ordering, so a
// media task that sees the flag set is guaranteed to see a complete
// endpoint (see the field comments in tincan_uac.hpp).
void TincanUac::publishMediaTarget()
{
    _rtpTx = 0;
    _rtpRx = 0;
    _lastTxErrno = 0;
    _mediaIpBe = (uint32_t)inet_addr(_remoteRtpIp.c_str());
    _mediaPortBe = htons((uint16_t)_remoteRtpPort);
    _mediaActive.store(true, std::memory_order_release);
}

// Disarm before the control path is allowed to disturb the endpoint or the
// std::string fields it came from.
void TincanUac::retireMediaTarget()
{
    _mediaActive.store(false, std::memory_order_release);
}

void TincanUac::resetDialog()
{
    retireMediaTarget();
    _awaitingAck = false;
    _pendingOk.clear();
    _callId.clear();
    _fromTag.clear();
    _remoteTag.clear();
    _inviteBranch.clear();
    _inviteCseq = 1;
    _authLine[0] = '\0';
    _peerExt.clear();
    _inVia.clear();
    _inFrom.clear();
    _inTo.clear();
    _inCallId.clear();
    _inCseqInvite.clear();
    _ourToTag.clear();
    _remoteRtpIp.clear();
    _remoteRtpPort = 0;
}

void TincanUac::sendToServer(const std::string &msg)
{
    sendToServer(msg.data(), msg.size());
}

void TincanUac::sendToServer(const char *msg, size_t len)
{
    sockaddr_in srv{};
    srv.sin_family = AF_INET;
    srv.sin_addr.s_addr = inet_addr(_serverIp.c_str());
    srv.sin_port = htons(_serverPort);
    sendto(_sipSock, msg, len, 0, (sockaddr *)&srv, sizeof(srv));
}

// ── message builders ────────────────────────────────────────────────────--
// Length of a snprintf() result, or 0 if it failed or was cut short.
static size_t fitted(int n, size_t cap)
{
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

bool TincanUac::buildRegister(const char *callId, const char *fromTag, uint32_t cseq)
{
    int n = std::snprintf(_reqBuf, sizeof(_reqBuf),
        "REGISTER sip:%s:%d SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu REGISTER\r\n"
        "Contact: <sip:%s@%s:%d;transport=UDP>\r\n"
        "Expires: %d\r\n"
        "%s"
        "Content-Length: 0\r\n\r\n",
        _serverIp.c_str(), _serverPort,
        _localIp.c_str(), _localSipPort, randBranch().c_str(),
        _selfExt.c_str(), _serverIp.c_str(), fromTag,
        _selfExt.c_str(), _serverIp.c_str(),
        callId, (unsigned long)cseq,
        _selfExt.c_str(), _localIp.c_str(), _localSipPort,
        POC_SIP_REG_EXPIRES, _authLine);
    _reqLen = fitted(n, sizeof(_reqBuf));
    return _reqLen > 0;
}

bool TincanUac::buildInvite(const std::string &calleeExt)
{
    char sdp[512];
    int sdpLen = std::snprintf(sdp, sizeof(sdp),
        "v=0\r\n"
        "o=%s 0 0 IN IP4 %s\r\n"
        "s=tdeck-max-phone\r\n"
        "c=IN IP4 %s\r\n"
        "t=0 0\r\n"
        "m=audio %d RTP/AVP %d\r\n"
        "a=rtpmap:%d PCMU/8000\r\n"
        "a=sendrecv\r\n",
        _selfExt.c_str(), _localIp.c_str(), _localIp.c_str(),
        _localRtpPort, POC_RTP_PAYLOAD_PCMU, POC_RTP_PAYLOAD_PCMU);

    int n = std::snprintf(_reqBuf, sizeof(_reqBuf),
        "INVITE sip:%s@%s:%d SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu INVITE\r\n"
        "Contact: <sip:%s@%s:%d;transport=UDP>\r\n"
        "%s"
        "Content-Type: application/sdp\r\n"
        "Content-Length: %d\r\n"
        "\r\n%s",
        calleeExt.c_str(), _serverIp.c_str(), _serverPort,
        _localIp.c_str(), _localSipPort, _inviteBranch.c_str(),
        _selfExt.c_str(), _serverIp.c_str(), _fromTag.c_str(),
        calleeExt.c_str(), _serverIp.c_str(),
        _callId.c_str(), (unsigned long)_inviteCseq,
        _selfExt.c_str(), _localIp.c_str(), _localSipPort,
        _authLine,
        sdpLen, sdp);
    _reqLen = fitted(n, sizeof(_reqBuf));
    return _reqLen > 0;
}

// ACK for a final response to our INVITE. For a 2xx it is a new transaction
// that repeats the INVITE's credentials, since an ACK cannot be challenged
// (RFC 3261 13.2.2.4, 22.1); for anything else it belongs to the INVITE's
// own transaction and must reuse its branch (17.1.1.3).
bool TincanUac::buildAck(bool for2xx)
{
    int n = std::snprintf(_ackBuf, sizeof(_ackBuf),
        "ACK sip:%s@%s:%d SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>;tag=%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu ACK\r\n"
        "%s"
        "Content-Length: 0\r\n\r\n",
        _peerExt.c_str(), _serverIp.c_str(), _serverPort,
        _localIp.c_str(), _localSipPort, for2xx ? randBranch().c_str() : _inviteBranch.c_str(),
        _selfExt.c_str(), _serverIp.c_str(), _fromTag.c_str(),
        _peerExt.c_str(), _serverIp.c_str(), _remoteTag.c_str(),
        _callId.c_str(), (unsigned long)_inviteCseq, for2xx ? _authLine : "");
    _ackLen = fitted(n, sizeof(_ackBuf));
    return _ackLen > 0;
}

std::string TincanUac::buildBye() const
{
    char msg[768];
    std::snprintf(msg, sizeof(msg),
        "BYE sip:%s@%s:%d SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>;tag=%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu BYE\r\n"
        "Content-Length: 0\r\n\r\n",
        _peerExt.c_str(), _serverIp.c_str(), _serverPort,
        _localIp.c_str(), _localSipPort, randBranch().c_str(),
        _selfExt.c_str(), _serverIp.c_str(), _fromTag.c_str(),
        _peerExt.c_str(), _serverIp.c_str(), _remoteTag.c_str(),
        _callId.c_str(), (unsigned long)(_inviteCseq + 1));
    return std::string(msg);
}

std::string TincanUac::buildCancel() const
{
    char msg[768];
    std::snprintf(msg, sizeof(msg),
        "CANCEL sip:%s@%s:%d SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=%s\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %lu CANCEL\r\n"
        "Content-Length: 0\r\n\r\n",
        _peerExt.c_str(), _serverIp.c_str(), _serverPort,
        _localIp.c_str(), _localSipPort, randBranch().c_str(),
        _selfExt.c_str(), _serverIp.c_str(), _fromTag.c_str(),
        _peerExt.c_str(), _serverIp.c_str(),
        _callId.c_str(), (unsigned long)_inviteCseq);
    return std::string(msg);
}

// UAS response to an inbound INVITE, echoing the request's Via/From/To/
// Call-ID/CSeq per RFC 3261 (we only add our own tag to To).
std::string TincanUac::buildInviteResponse(int code, const char *reason, bool withSdp) const
{
    char sdp[512];
    int sdpLen = 0;
    if (withSdp) {
        sdpLen = std::snprintf(sdp, sizeof(sdp),
            "v=0\r\n"
            "o=%s 0 0 IN IP4 %s\r\n"
            "s=tdeck-max-phone\r\n"
            "c=IN IP4 %s\r\n"
            "t=0 0\r\n"
            "m=audio %d RTP/AVP %d\r\n"
            "a=rtpmap:%d PCMU/8000\r\n"
            "a=sendrecv\r\n",
            _selfExt.c_str(), _localIp.c_str(), _localIp.c_str(),
            _localRtpPort, POC_RTP_PAYLOAD_PCMU, POC_RTP_PAYLOAD_PCMU);
    }

    // SipMessage's getVia()/getFrom()/getTo()/getCallID()/getCSeq() return
    // the RAW header line INCLUDING the field name (e.g. getVia() ->
    // "Via: SIP/2.0/UDP ..."), not just the value -- confirmed by reading
    // SipMessage.cpp's parse loop, which stores the whole matched line
    // (`_via = line;` etc). _inVia/_inFrom/_inTo/_inCallId/_inCseqInvite
    // were captured straight from those getters in handleInboundInvite(),
    // so they already carry their own field names. No "Via: "/"From: "/
    // etc. literal prefix belongs in these format strings, or the field
    // name doubles on the wire (a real bug this had until caught in
    // review: drawbridge/any real UAC discards a response with
    // "Via: Via: ...").
    char msg[1280];
    if (withSdp) {
        std::snprintf(msg, sizeof(msg),
            "SIP/2.0 %d %s\r\n"
            "%s\r\n"
            "%s\r\n"
            "%s;tag=%s\r\n"
            "%s\r\n"
            "%s\r\n"
            "Contact: <sip:%s@%s:%d;transport=UDP>\r\n"
            "Content-Type: application/sdp\r\n"
            "Content-Length: %d\r\n"
            "\r\n%s",
            code, reason, _inVia.c_str(), _inFrom.c_str(), _inTo.c_str(), _ourToTag.c_str(),
            _inCallId.c_str(), _inCseqInvite.c_str(),
            _selfExt.c_str(), _localIp.c_str(), _localSipPort,
            sdpLen, sdp);
    } else {
        std::snprintf(msg, sizeof(msg),
            "SIP/2.0 %d %s\r\n"
            "%s\r\n"
            "%s\r\n"
            "%s;tag=%s\r\n"
            "%s\r\n"
            "%s\r\n"
            "Content-Length: 0\r\n\r\n",
            code, reason, _inVia.c_str(), _inFrom.c_str(), _inTo.c_str(), _ourToTag.c_str(),
            _inCallId.c_str(), _inCseqInvite.c_str());
    }
    return std::string(msg);
}

// Generic 200 OK for an in-dialog request we didn't originate (BYE/CANCEL),
// echoing its own Via/From/To/Call-ID/CSeq verbatim -- those already carry
// both parties' tags since it's in-dialog, so no tag needs adding here.
// Same "getters already include the field name" caveat as
// buildInviteResponse() above applies to via/from/to/callId/cseq here.
std::string TincanUac::buildGenericResponse(const std::string &via, const std::string &from,
                                             const std::string &to, const std::string &callId,
                                             const std::string &cseq, int code, const char *reason) const
{
    char msg[768];
    std::snprintf(msg, sizeof(msg),
        "SIP/2.0 %d %s\r\n"
        "%s\r\n"
        "%s\r\n"
        "%s\r\n"
        "%s\r\n"
        "%s\r\n"
        "Content-Length: 0\r\n\r\n",
        code, reason, via.c_str(), from.c_str(), to.c_str(), callId.c_str(), cseq.c_str());
    return std::string(msg);
}

// ── digest auth (#28) ────────────────────────────────────────────────────--
bool TincanUac::answerChallenge(int code, const char *raw, size_t len,
                                const char *method, const char *uri)
{
    switch (_auth.onChallenge(raw, len, code)) {
        case SipAuth::Verdict::Retry:
            break;
        case SipAuth::Verdict::Rejected:
            ESP_LOGE(TAG, "%s: server refused our credentials (%d)", method, code);
            return false;
        case SipAuth::Verdict::NoCredentials:
            ESP_LOGE(TAG, "%s: server wants a login (%d) but POC_SIP_SECRET is not set", method, code);
            return false;
        case SipAuth::Verdict::Unanswerable:
            ESP_LOGE(TAG, "%s: %d without a usable challenge (need Digest, MD5)", method, code);
            return false;
    }
    // Hardware RNG. It is a true entropy source while the radio is on, and
    // nothing gets this far without Wi-Fi.
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    if (!_auth.authorize(method, uri, random, _authLine, sizeof(_authLine))) {
        ESP_LOGE(TAG, "%s: credentials do not fit in the request", method);
        return false;
    }
    ESP_LOGI(TAG, "%s challenged (%d); retrying with credentials", method, code);
    return true;
}

// ── REGISTER ─────────────────────────────────────────────────────────────--
bool TincanUac::registerExt()
{
    // One Call-ID and From tag for the whole attempt; the CSeq goes up with
    // each new request (RFC 3261 22.2).
    const std::string callId = "reg-" + IDGen::GenerateID(16) + "@" + _localIp;
    const std::string fromTag = IDGen::GenerateID(8);
    uint32_t cseq = 1;
    char uri[96];
    std::snprintf(uri, sizeof(uri), "sip:%s:%d", _serverIp.c_str(), _serverPort);

    _auth.begin();
    _authLine[0] = '\0';
    if (!buildRegister(callId.c_str(), fromTag.c_str(), cseq)) return false;
    ESP_LOGI(TAG, "REGISTER %s -> %s:%d", _selfExt.c_str(), _serverIp.c_str(), _serverPort);

    char rbuf[2048];
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (attempt % 2 == 0) sendToServer(_reqBuf, _reqLen);

        sockaddr_in src{};
        socklen_t sl = sizeof(src);
        int n = recvfrom(_sipSock, rbuf, sizeof(rbuf) - 1, 0, (sockaddr *)&src, &sl);
        if (n <= 0) continue;
        rbuf[n] = '\0';

        SipMessageFactory factory;
        auto parsed = factory.createMessage(std::string(rbuf, n), src);
        if (!parsed.has_value()) continue;
        int code = statusCode(parsed.value()->getType());
        if (code == 401 || code == 407) {
            // Only a challenge to the request we just sent counts. A second
            // copy for an earlier CSeq (we retransmit, so there can be one)
            // would otherwise read as our credentials being refused.
            auto &msg = *parsed.value();
            if (headerValue(msg.getCallID()) != callId ||
                !SipAuth::cseqMatches(msg.getCSeq(), cseq, "REGISTER")) continue;
            if (!answerChallenge(code, rbuf, n, "REGISTER", uri)) return false;
            if (!buildRegister(callId.c_str(), fromTag.c_str(), ++cseq)) return false;
            attempt = -1;   // new request, new timeout; answerChallenge() bounds this
            continue;
        }
        if (code == 200) {
            ESP_LOGI(TAG, "registered as %s", _selfExt.c_str());
            // Refresh at half the advertised lifetime -- standard practice,
            // leaves a full Expires/2 of slack to retry before the binding
            // actually lapses.
            _nextRegisterUs = esp_timer_get_time() +
                              (int64_t)(POC_SIP_REG_EXPIRES / 2) * 1000000LL;
            return true;
        }
        if (code >= 400) { ESP_LOGE(TAG, "REGISTER rejected (%d)", code); return false; }
    }
    ESP_LOGW(TAG, "no REGISTER response from %s:%d", _serverIp.c_str(), _serverPort);
    return false;
}

bool TincanUac::maintainRegistration()
{
    if (_nextRegisterUs == 0) return false;                 // never registered yet
    if (esp_timer_get_time() < _nextRegisterUs) return false; // not due
    // Don't stall an active call's signalling to re-register; the binding
    // has Expires/2 of slack, so deferring past the call is safe.
    if (_state != State::Idle) return false;

    ESP_LOGI(TAG, "refreshing registration for %s", _selfExt.c_str());
    if (registerExt()) return false;   // success reschedules _nextRegisterUs

    // Failed: retry in 60s rather than hammering, and report it so the UI
    // can show the phone is no longer reachable.
    _nextRegisterUs = esp_timer_get_time() + 60LL * 1000000LL;
    ESP_LOGW(TAG, "registration refresh failed; retrying in 60s");
    return true;
}

// ── outbound INVITE (via server) ────────────────────────────────────────--
bool TincanUac::placeCall(const std::string &calleeExt)
{
    if (_state != State::Idle) { ESP_LOGW(TAG, "placeCall() while not idle"); return false; }

    resetDialog();
    _peerExt = calleeExt;
    // _callId holds the bare Call-ID VALUE ("id@host"), not a raw header
    // line -- consistent with what answer() stores for inbound-established
    // calls (see its own comment) so BYE-matching and rebuilding in-dialog
    // requests both work the same way regardless of call direction.
    _callId = IDGen::GenerateID(16) + "@" + _localIp;
    _fromTag = IDGen::GenerateID(8);
    _inviteBranch = randBranch();
    char uri[128];
    _auth.begin();
    if (fitted(std::snprintf(uri, sizeof(uri), "sip:%s@%s:%d", calleeExt.c_str(),
                             _serverIp.c_str(), _serverPort), sizeof(uri)) == 0 ||
        !buildInvite(calleeExt)) {
        ESP_LOGE(TAG, "INVITE does not fit; number too long?");
        return false;
    }
    _state = State::Calling;
    ESP_LOGI(TAG, "INVITE %s via %s:%d", calleeExt.c_str(), _serverIp.c_str(), _serverPort);

    char rbuf[2048];
    // Wait up to ~120s for the callee to answer. Retransmit only in the first
    // few seconds as a UDP-loss guard, and ONLY until the far end proves it
    // heard us.
    //
    // This used to gate retransmission on the loop counter alone, and the
    // provisional-response branch below reaches this via `continue` -- so
    // receiving 180 Ringing advanced `attempt` and the INVITE went out again
    // on attempts 2 and 4, while the callee's phone was already ringing. On a
    // real PSTN call through 3CX that presented as the phone ringing twice.
    // RFC 3261 17.1.1.2 is explicit: retransmission ceases on receipt of ANY
    // response, provisional included.
    bool answered = false;
    int sinceNew = 0;   // loop passes since the current INVITE was built
    for (int attempt = 0; attempt < 240; ++attempt, ++sinceNew) {
        if (!answered && sinceNew < 6 && sinceNew % 2 == 0) sendToServer(_reqBuf, _reqLen);

        sockaddr_in src{};
        socklen_t sl = sizeof(src);
        int n = recvfrom(_sipSock, rbuf, sizeof(rbuf) - 1, 0, (sockaddr *)&src, &sl);
        if (n <= 0) continue;
        rbuf[n] = '\0';

        SipMessageFactory factory;
        auto parsed = factory.createMessage(std::string(rbuf, n), src);
        if (!parsed.has_value()) continue;
        auto msg = parsed.value();

        int code = statusCode(msg->getType());
        ESP_LOGI(TAG, "<- %.*s", (int)msg->getType().size(), msg->getType().data());

        const bool challenged = (code == 401 || code == 407);
        if (challenged) {
            if (headerValue(msg->getCallID()) != _callId) continue;
            if (!SipAuth::cseqMatches(msg->getCSeq(), _inviteCseq, "INVITE")) {
                // The server repeating the challenge we already answered: our
                // ACK got lost. Repeat it; this says nothing about the retry.
                if (SipAuth::cseqMatches(msg->getCSeq(), _inviteCseq - 1, "INVITE"))
                    sendToServer(_ackBuf, _ackLen);
                continue;
            }
        }

        // Any response at all stops retransmission -- the far end has the
        // INVITE, and sending it again forks a second leg.
        answered = true;
        if (code == 100 || code == 180 || code == 183) continue;
        if (code == 200) {
            _remoteTag = extractParam(msg->getTo(), ";tag=");
            learnRemoteMedia(msg.get());
            if (buildAck(true)) sendToServer(_ackBuf, _ackLen);
            _rtpSeq = (uint16_t)esp_random();
            _rtpTs = esp_random();
            _rtpSsrc = esp_random();
            publishMediaTarget();   // arm the audio task (see hpp field notes)
            _state = State::InCall;
            ESP_LOGI(TAG, "200 OK -> ACK; media to %s:%d", _remoteRtpIp.c_str(), _remoteRtpPort);
            return _remoteRtpPort > 0 && !_remoteRtpIp.empty();
        }
        if (challenged) {
            // The server repeats a final response until it is ACKed.
            _remoteTag = extractParam(msg->getTo(), ";tag=");
            if (buildAck(false)) sendToServer(_ackBuf, _ackLen);
            if (answerChallenge(code, rbuf, n, "INVITE", uri)) {
                _remoteTag.clear();
                _inviteBranch = randBranch();
                ++_inviteCseq;
                if (buildInvite(calleeExt)) {
                    answered = false;
                    sinceNew = -1;
                    continue;
                }
            }
        }
        if (code >= 400) {
            ESP_LOGW(TAG, "call to %s rejected (%d)", calleeExt.c_str(), code);
            _state = State::Idle;
            return false;
        }
    }
    ESP_LOGW(TAG, "no final response to INVITE (is %s registered?)", calleeExt.c_str());
    _state = State::Idle;
    return false;
}

// ── inbound handling ─────────────────────────────────────────────────────--
void TincanUac::handleInboundInvite(const std::string &raw)
{
    if (_state != State::Idle) {
        // Already on a call -- decline politely rather than silently drop.
        sockaddr_in dummy{};
        SipMessageFactory factory;
        auto parsed = factory.createMessage(raw, dummy);
        if (!parsed.has_value()) return;
        auto msg = parsed.value();
        std::string resp = buildGenericResponse(std::string(msg->getVia()), std::string(msg->getFrom()),
                                                  std::string(msg->getTo()) + ";tag=" + IDGen::GenerateID(8),
                                                  std::string(msg->getCallID()), std::string(msg->getCSeq()),
                                                  486, "Busy Here");
        sendToServer(resp);
        return;
    }

    sockaddr_in dummy{};
    SipMessageFactory factory;
    auto parsed = factory.createMessage(raw, dummy);
    if (!parsed.has_value()) return;
    auto msg = parsed.value();

    resetDialog();
    _inVia = std::string(msg->getVia());
    _inFrom = std::string(msg->getFrom());
    _inTo = std::string(msg->getTo());
    _inCallId = std::string(msg->getCallID());
    _inCseqInvite = std::string(msg->getCSeq());
    _ourToTag = IDGen::GenerateID(8);

    // Prefer the From display name, fall back to the URI user part. On
    // drawbridge's inbound anchor fork the URI user is our own extension and
    // only the display name holds the PSTN caller (#48); on a direct
    // extension-to-extension INVITE there is usually no display name and the
    // URI user is the right answer. Taking the display name first is correct
    // for both.
    _peerExt = displayName(_inFrom);
    if (_peerExt.empty()) _peerExt = std::string(msg->getFromNumber());

    // May legitimately find nothing: a delayed-offer INVITE carries no SDP,
    // and the endpoint then arrives in the ACK. handleInboundAck() picks it
    // up and publishes; answer() below deliberately does not.
    learnRemoteMedia(msg.get());

    _state = State::Ringing;
    ESP_LOGI(TAG, "<- INVITE from %s (caller %s)%s", _peerExt.c_str(), _inFrom.c_str(),
             _remoteRtpPort > 0 ? "" : " [delayed offer -- media endpoint deferred to ACK]");
    sendToServer(buildInviteResponse(180, "Ringing", false));
}

void TincanUac::handleInboundBye(const std::string &raw)
{
    sockaddr_in dummy{};
    SipMessageFactory factory;
    auto parsed = factory.createMessage(raw, dummy);
    if (!parsed.has_value()) return;
    auto msg = parsed.value();

    // Always ack the BYE, whether or not it matches a call we think is
    // active -- an unmatched BYE is still owed a 200 OK by the transaction
    // layer contract, and silently dropping it (as tincan's PoC did) just
    // makes the peer retransmit.
    sendToServer(buildGenericResponse(std::string(msg->getVia()), std::string(msg->getFrom()),
                                       std::string(msg->getTo()), std::string(msg->getCallID()),
                                       std::string(msg->getCSeq()), 200, "OK"));

    // getCallID() returns the raw header line ("Call-ID: id@host"); _callId
    // holds just the bare value, so strip the prefix before comparing.
    const std::string byeCallId = headerValue(msg->getCallID());
    if (_state == State::InCall && byeCallId == _callId) {
        ESP_LOGI(TAG, "<- BYE (peer hung up)");
        resetDialog();
        _state = State::Idle;
        _callEndedPending = true;
        return;
    }

    // We 200-OK'd it above, so the far end and the PBX both consider the call
    // torn down -- but our own state machine did not, which strands the UI in
    // "In Call" with no way out but a reset. Say exactly which half of the
    // guard failed; guessing at this from the outside is what made it look
    // like the BYE was never delivered at all.
    ESP_LOGW(TAG, "<- BYE ACKed but NOT matched: state=%d (InCall=%d), "
                  "their Call-ID '%s' vs ours '%s'",
             (int)_state, (int)State::InCall, byeCallId.c_str(), _callId.c_str());

    // Tear down anyway when we have no better information. A BYE arriving
    // while we believe we are in a call means the call is over regardless of
    // whose dialog bookkeeping is wrong -- and a phone stuck off-hook is a
    // worse failure than a dialog matched too loosely.
    if (_state == State::InCall) {
        ESP_LOGW(TAG, "tearing down anyway -- refusing to strand the call");
        resetDialog();
        _state = State::Idle;
        _callEndedPending = true;
    }
}

void TincanUac::handleInboundCancel(const std::string &raw)
{
    sockaddr_in dummy{};
    SipMessageFactory factory;
    auto parsed = factory.createMessage(raw, dummy);
    if (!parsed.has_value()) return;
    auto msg = parsed.value();

    sendToServer(buildGenericResponse(std::string(msg->getVia()), std::string(msg->getFrom()),
                                       std::string(msg->getTo()), std::string(msg->getCallID()),
                                       std::string(msg->getCSeq()), 200, "OK"));

    if (_state == State::Ringing && std::string(msg->getCallID()) == _inCallId) {
        ESP_LOGI(TAG, "<- CANCEL (caller gave up)");
        sendToServer(buildInviteResponse(487, "Request Terminated", false));
        resetDialog();
        _state = State::Idle;
        _callEndedPending = true;
    }
}

void TincanUac::poll()
{
    // Time-based work first: must run even on ticks with no inbound packet
    // (the whole point is that the ACK never arrived).
    tickOkRetransmit();

    char rbuf[2048];
    sockaddr_in src{};
    socklen_t sl = sizeof(src);
    int n = recvfrom(_sipSock, rbuf, sizeof(rbuf) - 1, MSG_DONTWAIT, (sockaddr *)&src, &sl);
    if (n <= 0) return;
    rbuf[n] = '\0';
    std::string raw(rbuf, n);

    // registerExt()/placeCall() drain their own responses inline and never
    // run concurrently with poll() on this single-threaded loop, so we only
    // need to handle unsolicited requests here.
    if (raw.rfind("INVITE ", 0) == 0) handleInboundInvite(raw);
    else if (raw.rfind("BYE ", 0) == 0) handleInboundBye(raw);
    else if (raw.rfind("CANCEL ", 0) == 0) handleInboundCancel(raw);
    else if (raw.rfind("ACK ", 0) == 0) handleInboundAck(raw);
    else if (raw.rfind("OPTIONS ", 0) == 0) handleInboundOptions(raw);
    // Any other in-dialog chatter: nothing else to do for this PoC.
}

// OPTIONS is drawbridge's liveness probe, NOT optional chatter. Its registrar
// prunes any binding whose client hasn't answered one within 15 s
// ("Pruning client due to missed OPTIONS keepalive pings" in
// RequestsHandler::sweepExpired), regardless of the Expires we negotiated.
// Ignoring it made us register successfully and then silently disappear from
// the registrar ~15 s later -- the phone looks fine and simply never rings.
void TincanUac::handleInboundOptions(const std::string &raw)
{
    sockaddr_in dummy{};
    SipMessageFactory factory;
    auto parsed = factory.createMessage(raw, dummy);
    if (!parsed.has_value()) return;
    auto msg = parsed.value();

    sendToServer(buildGenericResponse(std::string(msg->getVia()), std::string(msg->getFrom()),
                                       std::string(msg->getTo()), std::string(msg->getCallID()),
                                       std::string(msg->getCSeq()), 200, "OK"));
    ESP_LOGD(TAG, "<- OPTIONS, replied 200 (keepalive)");
}

// The ACK completing an inbound INVITE we answered. Stops 2xx retransmit.
void TincanUac::handleInboundAck(const std::string &raw)
{
    if (!_awaitingAck) return;
    sockaddr_in dummy{};
    SipMessageFactory factory;
    auto parsed = factory.createMessage(raw, dummy);
    if (!parsed.has_value()) return;
    if (headerValue(parsed.value()->getCallID()) != _callId) return;

    _awaitingAck = false;
    _pendingOk.clear();

    // Delayed offer (#48): we answered an SDP-less INVITE with our own offer,
    // so THIS ACK carries the far end's answer and is the first time the media
    // endpoint exists. Publish it here rather than in answer(). Ordering is
    // safe -- the audio task is still disarmed, so this is the same
    // fill-then-arm sequence publishMediaTarget() documents.
    if (!_mediaActive.load(std::memory_order_acquire) && _state == State::InCall) {
        if (learnRemoteMedia(parsed.value().get())) {
            publishMediaTarget();
            ESP_LOGI(TAG, "<- ACK carried the SDP answer; media to %s:%d",
                     _remoteRtpIp.c_str(), _remoteRtpPort);
        } else {
            // Nothing to send RTP to. Audio stays disarmed rather than
            // broadcasting to 255.255.255.255:0, and the log says why.
            ESP_LOGE(TAG, "<- ACK with no usable SDP answer -- no media endpoint, "
                          "call will be receive-only");
        }
        return;
    }

    ESP_LOGI(TAG, "<- ACK (call fully established)");
}

// Retransmit the 200 OK until ACKed, per RFC 3261 -- interval starts at T1
// (500ms), doubles, ceiling T2 (4s), give up at 64*T1 (32s).
void TincanUac::tickOkRetransmit()
{
    if (!_awaitingAck) return;
    int64_t now = esp_timer_get_time();

    if (now >= _ackGiveUpUs) {
        // Caller never ACKed. Per RFC 3261 the UAS must terminate the
        // dialog with a BYE rather than sit in a half-open call.
        ESP_LOGW(TAG, "no ACK after 32s -- tearing down the call");
        _awaitingAck = false;
        _pendingOk.clear();
        if (_state == State::InCall) {
            sendToServer(buildBye());
            resetDialog();
            _state = State::Idle;
            _callEndedPending = true;
        }
        return;
    }

    if (now < _nextOkRetransmitUs) return;
    ESP_LOGW(TAG, "no ACK yet -- retransmitting 200 OK");
    sendToServer(_pendingOk);
    _okRetransmitMs = (_okRetransmitMs * 2 > 4000) ? 4000 : _okRetransmitMs * 2;
    _nextOkRetransmitUs = now + (int64_t)_okRetransmitMs * 1000LL;
}

bool TincanUac::answer()
{
    if (_state != State::Ringing) { ESP_LOGW(TAG, "answer() with no ringing call"); return false; }

    // Hold the exact bytes for retransmit -- RFC 3261 puts responsibility
    // for getting a 2xx through on the UAS, not the transaction layer.
    _pendingOk = buildInviteResponse(200, "OK", true);
    sendToServer(_pendingOk);
    _awaitingAck = true;
    _okRetransmitMs = 500;                                        // T1
    _nextOkRetransmitUs = esp_timer_get_time() + 500LL * 1000LL;
    _ackGiveUpUs = esp_timer_get_time() + 32LL * 1000000LL;       // 64*T1

    // Adopt the inbound dialog as the active one, in the same fields
    // placeCall() uses, so buildBye()/buildAck() work uniformly regardless
    // of call direction. _inCallId is the raw header line ("Call-ID:
    // id@host") captured for echoing verbatim in the INVITE response above
    // -- strip the prefix here so _callId consistently holds just the bare
    // value, matching what placeCall() stores and what buildBye()/
    // handleInboundBye()'s matching now expect regardless of call direction.
    _callId = headerValue(_inCallId);
    _fromTag = _ourToTag;
    _remoteTag = extractParam(_inFrom, ";tag=");

    _rtpSeq = (uint16_t)esp_random();
    _rtpTs = esp_random();
    _rtpSsrc = esp_random();

    // Only arm the audio task if the offer actually named an endpoint. On a
    // delayed-offer INVITE it hasn't yet -- the answer is in the ACK, and
    // handleInboundAck() publishes there. Publishing an unset endpoint here is
    // what made drawbridge's inbound ring-all one-way (#48).
    _state = State::InCall;
    if (_remoteRtpPort > 0 && !_remoteRtpIp.empty()) {
        publishMediaTarget();   // arm the audio task (see hpp field notes)
        ESP_LOGI(TAG, "answered; media to %s:%d", _remoteRtpIp.c_str(), _remoteRtpPort);
    } else {
        ESP_LOGI(TAG, "answered; awaiting SDP answer in the ACK before arming media");
    }
    return true;
}

void TincanUac::reject()
{
    if (_state != State::Ringing) return;
    sendToServer(buildInviteResponse(486, "Busy Here", false));
    resetDialog();
    _state = State::Idle;
}

bool TincanUac::callEnded()
{
    bool v = _callEndedPending;
    _callEndedPending = false;
    return v;
}

void TincanUac::hangup()
{
    switch (_state) {
        case State::InCall:
            sendToServer(buildBye());
            ESP_LOGI(TAG, "BYE sent");
            break;
        case State::Calling:
            sendToServer(buildCancel());
            ESP_LOGI(TAG, "CANCEL sent (gave up waiting for answer)");
            break;
        case State::Ringing:
            reject();
            return; // reject() already resets state without setting callEnded
        default:
            return;
    }
    resetDialog();
    _state = State::Idle;
}

// ── media ────────────────────────────────────────────────────────────────--
// Both media functions run on the dedicated audio task, NOT the main loop.
// They deliberately read only _mediaActive/_mediaIpBe/_mediaPortBe (POD,
// published with release ordering) and the RTP counters they alone own --
// never _state or _remoteRtpIp, which the control path mutates.
void TincanUac::sendAudioFrame(const int16_t *pcm, size_t samples)
{
    if (!_mediaActive.load(std::memory_order_acquire) || samples == 0) return;
    // Backstop: an unset endpoint resolves to 255.255.255.255:0, which floods
    // the LAN broadcast address instead of failing loudly. Nothing should arm
    // media without an endpoint any more (#48) -- this makes a regression
    // silent-and-local rather than silent-and-on-the-wire.
    if (_mediaPortBe == 0 || _mediaIpBe == 0 || _mediaIpBe == 0xFFFFFFFFu) return;
    uint8_t pkt[RTP_HEADER_LEN + POC_FRAME_SAMPLES];
    if (samples > POC_FRAME_SAMPLES) samples = POC_FRAME_SAMPLES;

    g711_ulaw_encode_buf(pcm, pkt + RTP_HEADER_LEN, samples);
    rtp_write_header(pkt, POC_RTP_PAYLOAD_PCMU, 0, _rtpSeq, _rtpTs, _rtpSsrc);
    _rtpSeq++;
    _rtpTs += samples;

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = _mediaIpBe;
    dst.sin_port = _mediaPortBe;
    int rc = sendto(_rtpSock, pkt, RTP_HEADER_LEN + samples, 0,
                    (const sockaddr *)&dst, sizeof(dst));
    // A failing sendto() used to be invisible here, which made "the far end
    // hears nothing" indistinguishable from a codec fault. Record it instead;
    // audio_task prints it with the counters.
    if (rc < 0) _lastTxErrno = errno;
    else        _rtpTx++;
}

size_t TincanUac::recvAudioFrame(int16_t *pcm, size_t maxSamples)
{
    if (!_mediaActive.load(std::memory_order_acquire)) return 0;
    uint8_t rx[RTP_HEADER_LEN + POC_FRAME_SAMPLES * 2];
    int n = recvfrom(_rtpSock, rx, sizeof(rx), MSG_DONTWAIT, nullptr, nullptr);
    if (n <= (int)RTP_HEADER_LEN) return 0;

    _rtpRx++;
    size_t plen = n - RTP_HEADER_LEN;
    if (plen > maxSamples) plen = maxSamples;
    g711_ulaw_decode_buf(rx + RTP_HEADER_LEN, pcm, plen);
    return plen;
}

// Drop any RTP the far end sent before we started pumping (or while the
// speaker was starved). Without this the socket backlog is played out as a
// burst of stale audio and every subsequent frame inherits that latency --
// the "one-way delay climbs for the whole call" symptom.
void TincanUac::flushRtpBacklog()
{
    if (_rtpSock < 0) return;
    uint8_t scratch[RTP_HEADER_LEN + POC_FRAME_SAMPLES * 2];
    int dropped = 0;
    while (recvfrom(_rtpSock, scratch, sizeof(scratch), MSG_DONTWAIT, nullptr, nullptr) > 0) {
        if (++dropped > 200) break;   // bounded; never spin on a flooding peer
    }
    if (dropped > 0) ESP_LOGD(TAG, "flushed %d stale RTP packet(s)", dropped);
}
