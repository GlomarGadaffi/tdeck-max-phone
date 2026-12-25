// Runs the real TincanUac (tincan_uac.cpp, not a copy) against a scripted
// registrar/proxy to check its 401/407 behaviour (#28): what goes on the wire,
// in what order, and when it stops. Sockets, clock and RNG are the fakes in
// test/stubs, so a 6 s REGISTER timeout costs nothing.
#include "tincan_uac.hpp"
#include "sip_auth.hpp"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

// ── fakes ────────────────────────────────────────────────────────────────
static std::vector<std::string> g_sent;
static std::deque<std::string> g_inbox;
static std::function<void(const std::string &)> g_server;
static std::string g_log;
static int64_t g_nowUs = 0;
static uint32_t g_rand = 1;

int fake_socket() { static int fd = 3; return fd++; }

int fake_sendto(int, const void *data, size_t len)
{
    std::string msg(static_cast<const char *>(data), len);
    g_sent.push_back(msg);
    if (g_server) g_server(msg);
    return (int)len;
}

int fake_recvfrom(int, void *buf, size_t len, int)
{
    if (g_inbox.empty()) { g_nowUs += 500 * 1000; return -1; }   // SO_RCVTIMEO
    std::string msg = g_inbox.front();
    g_inbox.pop_front();
    size_t n = msg.size() < len ? msg.size() : len;
    std::memcpy(buf, msg.data(), n);
    return (int)n;
}

void fake_log(const char *fmt, ...)
{
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_log += line;
    g_log += '\n';
}

uint32_t esp_random() { g_rand = g_rand * 1664525u + 1013904223u; return g_rand >> 4; }
void esp_fill_random(void *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) static_cast<uint8_t *>(buf)[i] = (uint8_t)esp_random();
}
int64_t esp_timer_get_time() { return g_nowUs; }

// ── helpers ──────────────────────────────────────────────────────────────
static int g_failures = 0, g_checks = 0;
static void check(bool ok, const char *what)
{
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %s %s\n", ok ? "ok:  " : "FAIL:", what);
}

static std::string header(const std::string &msg, const std::string &name)
{
    size_t p = msg.find("\r\n" + name + ": ");
    if (p == std::string::npos) return {};
    p += name.size() + 4;
    return msg.substr(p, msg.find("\r\n", p) - p);
}

static std::string between(const std::string &s, const std::string &a, const std::string &b)
{
    size_t p = s.find(a);
    if (p == std::string::npos) return {};
    p += a.size();
    return s.substr(p, s.find(b, p) - p);
}

static bool isMethod(const std::string &m, const char *method)
{
    return m.rfind(std::string(method) + " ", 0) == 0;
}

static std::vector<std::string> sentOf(const char *method)
{
    std::vector<std::string> v;
    for (auto &m : g_sent) if (isMethod(m, method)) v.push_back(m);
    return v;
}

static std::string reply(const std::string &req, const char *status, const std::string &extra = "",
                         const std::string &body = "")
{
    return std::string("SIP/2.0 ") + status + "\r\n"
           "Via: " + header(req, "Via") + "\r\n"
           "From: " + header(req, "From") + "\r\n"
           "To: " + header(req, "To") + ";tag=srv" + between(header(req, "CSeq"), "", " ") + "\r\n"
           "Call-ID: " + header(req, "Call-ID") + "\r\n"
           "CSeq: " + header(req, "CSeq") + "\r\n" + extra +
           (body.empty() ? "" : "Content-Type: application/sdp\r\n") +
           "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

static std::string challenge(const char *hdr, const char *nonce, const char *more = "")
{
    return std::string(hdr) + ": Digest realm=\"pocketdial\", nonce=\"" + nonce +
           "\", qop=\"auth\", algorithm=MD5" + more + "\r\n";
}

static const char *kSecret = "correct-horse";

// Does the request carry the right answer to `nonce`? Recomputed from the
// credential's own fields, the way a registrar does it.
static bool credentialValid(const std::string &req, const char *hdr, const char *nonce, const char *nc)
{
    std::string a = header(req, hdr);
    if (a.empty()) return false;
    std::string uri = between(a, "uri=\"", "\"");
    std::string method = req.substr(0, req.find(' '));
    std::string requestUri = between(req, " ", " ");
    char want[33];
    SipAuth::computeResponse("1002", "pocketdial", kSecret, method.c_str(), uri.c_str(), nonce, nc,
                             between(a, "cnonce=\"", "\"").c_str(), true, want);
    return uri == requestUri && between(a, " nonce=\"", "\"") == nonce &&
           between(a, "nc=", ",") == nc && between(a, "response=\"", "\"") == want;
}

static void reset() { g_sent.clear(); g_inbox.clear(); g_server = nullptr; g_log.clear(); }

static void start(TincanUac &uac, const char *secret)
{
    reset();
    uac.init("192.168.1.50", 5060, 4000, "192.168.1.10", 5060, "1002");
    check(uac.setCredentials("", secret), "credentials accepted");
}

int main()
{
    std::printf("[REGISTER: challenged, then accepted]\n");
    {
        TincanUac uac;
        start(uac, kSecret);
        g_server = [](const std::string &m) {
            if (credentialValid(m, "Authorization", "n1", "00000001")) g_inbox.push_back(reply(m, "200 OK"));
            else g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n1")));
        };
        check(uac.registerExt(), "registers after a 401");
        auto r = sentOf("REGISTER");
        check(r.size() == 2, "exactly two REGISTERs sent");
        if (r.size() == 2) {
            check(header(r[0], "Authorization").empty(), "first REGISTER carries no credentials");
            check(header(r[0], "CSeq") == "1 REGISTER" && header(r[1], "CSeq") == "2 REGISTER", "CSeq incremented");
            check(header(r[0], "Call-ID") == header(r[1], "Call-ID"), "same Call-ID");
            check(header(r[0], "From") == header(r[1], "From"), "same From tag");
            check(header(r[0], "Via") != header(r[1], "Via"), "new Via branch");
        }

        // The refresh gets the SAME nonce back: nc must move on, not repeat.
        g_sent.clear();
        g_server = [](const std::string &m) {
            if (credentialValid(m, "Authorization", "n1", "00000002")) g_inbox.push_back(reply(m, "200 OK"));
            else g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n1")));
        };
        check(uac.registerExt(), "refresh with a reused nonce sends nc=00000002");
        check(g_log.find(kSecret) == std::string::npos, "secret never logged");
        check(g_log.find("response=") == std::string::npos, "credential never logged");
    }

    std::printf("[REGISTER: wrong secret]\n");
    {
        TincanUac uac;
        start(uac, "wrong");
        int n = 0;
        g_server = [&n](const std::string &m) {
            std::string nonce = "n" + std::to_string(++n);   // fresh nonce, no stale
            g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", nonce.c_str())));
        };
        check(!uac.registerExt(), "fails");
        check(sentOf("REGISTER").size() == 2, "one credentialed try, then stops");
    }

    std::printf("[REGISTER: stale nonce]\n");
    {
        TincanUac uac;
        start(uac, kSecret);
        g_server = [](const std::string &m) {
            if (credentialValid(m, "Authorization", "n2", "00000001")) g_inbox.push_back(reply(m, "200 OK"));
            else if (header(m, "Authorization").empty())
                g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n1")));
            else
                g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n2", ", stale=true")));
        };
        check(uac.registerExt(), "stale=true is retried with the new nonce");
        check(sentOf("REGISTER").size() == 3, "three REGISTERs");

        start(uac, kSecret);
        int n = 0;
        g_server = [&n](const std::string &m) {
            std::string nonce = "s" + std::to_string(++n);
            g_inbox.push_back(reply(m, "401 Unauthorized",
                                    challenge("WWW-Authenticate", nonce.c_str(), ", stale=true")));
        };
        check(!uac.registerExt(), "a server that always says stale fails");
        check(sentOf("REGISTER").size() == 3, "and is bounded at three REGISTERs");
    }

    std::printf("[REGISTER: duplicate and foreign 401s]\n");
    {
        TincanUac uac;
        start(uac, kSecret);
        g_server = [](const std::string &m) {
            if (credentialValid(m, "Authorization", "n1", "00000001")) { g_inbox.push_back(reply(m, "200 OK")); return; }
            std::string r = reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n1"));
            g_inbox.push_back(r);
            g_inbox.push_back(r);   // the answer to a retransmitted REGISTER
        };
        check(uac.registerExt(), "a duplicate 401 for the old CSeq is not a rejection");

        start(uac, kSecret);
        g_server = [](const std::string &) {
            g_inbox.push_back("SIP/2.0 401 Unauthorized\r\nVia: x\r\nFrom: <sip:a@b>\r\nTo: <sip:a@b>\r\n"
                              "Call-ID: someone-else\r\nCSeq: 1 REGISTER\r\n" +
                              challenge("WWW-Authenticate", "evil") + "Content-Length: 0\r\n\r\n");
        };
        check(!uac.registerExt(), "a 401 with another Call-ID does not register");
        bool leaked = false;
        for (auto &m : g_sent) leaked = leaked || !header(m, "Authorization").empty();
        check(!leaked, "and gets no credentials");
    }

    std::printf("[REGISTER: cannot answer]\n");
    {
        TincanUac uac;
        start(uac, "");
        g_server = [](const std::string &m) {
            g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", "n1")));
        };
        check(!uac.registerExt() && g_sent.size() == 1, "no secret configured: one REGISTER, then fails");
        check(g_log.find("POC_SIP_SECRET") != std::string::npos, "log names the setting to fill in");

        start(uac, kSecret);
        g_server = [](const std::string &m) {
            g_inbox.push_back(reply(m, "401 Unauthorized",
                                    "WWW-Authenticate: Digest realm=\"r\", nonce=\"" + std::string(900, 'n') + "\"\r\n"));
        };
        check(!uac.registerExt() && g_sent.size() == 1, "oversized nonce refused");

        start(uac, "");
        g_server = [](const std::string &m) { g_inbox.push_back(reply(m, "200 OK")); };
        check(uac.registerExt() && g_sent.size() == 1, "open registrar still works without a secret");
    }

    const std::string sdp = "v=0\r\no=- 0 0 IN IP4 192.168.1.10\r\ns=x\r\nc=IN IP4 192.168.1.77\r\nt=0 0\r\n"
                            "m=audio 41234 RTP/AVP 0\r\n";
    std::printf("[INVITE: 407, then answered]\n");
    {
        TincanUac uac;
        start(uac, kSecret);
        std::string first407;
        g_server = [&](const std::string &m) {
            if (!isMethod(m, "INVITE")) return;
            if (credentialValid(m, "Proxy-Authorization", "p1", "00000001")) {
                g_inbox.push_back(first407);   // late retransmit of the old 407
                g_inbox.push_back(reply(m, "180 Ringing"));
                g_inbox.push_back(reply(m, "200 OK", "", sdp));
            } else {
                first407 = reply(m, "407 Proxy Authentication Required", challenge("Proxy-Authenticate", "p1"));
                g_inbox.push_back(first407);
            }
        };
        check(uac.placeCall("777"), "call connects after a 407");
        auto inv = sentOf("INVITE");
        auto ack = sentOf("ACK");
        check(inv.size() == 2, "exactly two INVITEs (no second fork)");
        check(ack.size() == 3, "ACK for the 407, for its retransmit, and for the 200");
        if (inv.size() == 2 && ack.size() == 3) {
            check(header(inv[0], "CSeq") == "1 INVITE" && header(inv[1], "CSeq") == "2 INVITE", "INVITE CSeq incremented");
            check(header(inv[0], "Via") != header(inv[1], "Via"), "new INVITE branch");
            check(header(inv[0], "Call-ID") == header(inv[1], "Call-ID"), "same Call-ID");
            check(inv[1].find("m=audio 4000") != std::string::npos, "retry still carries the SDP offer");
            check(header(ack[0], "Via") == header(inv[0], "Via"), "407's ACK reuses the INVITE's branch");
            check(header(ack[0], "CSeq") == "1 ACK", "407's ACK has the INVITE's CSeq");
            check(header(ack[0], "To").find("tag=srv1") != std::string::npos, "407's ACK carries its To tag");
            check(ack[1] == ack[0], "the retransmit gets the same ACK");
            check(header(ack[2], "CSeq") == "2 ACK", "200's ACK has the new CSeq");
            check(header(ack[2], "Via") != header(inv[1], "Via"), "200's ACK is its own transaction");
            check(header(ack[2], "Proxy-Authorization") == header(inv[1], "Proxy-Authorization"),
                  "200's ACK repeats the INVITE's credentials (RFC 3261 22.1)");
        }
        uac.hangup();
        auto bye = sentOf("BYE");
        check(bye.size() == 1 && header(bye[0], "CSeq") == "3 BYE", "BYE CSeq follows the INVITE's");
    }

    std::printf("[INVITE: credentials rejected]\n");
    {
        TincanUac uac;
        start(uac, "wrong");
        int n = 0;
        g_server = [&n](const std::string &m) {
            if (!isMethod(m, "INVITE")) return;
            std::string nonce = "p" + std::to_string(++n);
            g_inbox.push_back(reply(m, "401 Unauthorized", challenge("WWW-Authenticate", nonce.c_str())));
        };
        check(!uac.placeCall("777"), "call fails");
        check(sentOf("INVITE").size() == 2 && sentOf("ACK").size() == 2, "two INVITEs, both 401s ACKed");
    }

    std::printf("[INVITE: no challenge]\n");
    {
        TincanUac uac;
        start(uac, "");
        g_server = [&](const std::string &m) {
            if (isMethod(m, "INVITE")) g_inbox.push_back(reply(m, "200 OK", "", sdp));
        };
        check(uac.placeCall("777"), "unchallenged call connects");
        uac.hangup();
        auto ack = sentOf("ACK");
        auto bye = sentOf("BYE");
        check(ack.size() == 1 && header(ack[0], "CSeq") == "1 ACK", "ACK CSeq unchanged (1)");
        check(bye.size() == 1 && header(bye[0], "CSeq") == "2 BYE", "BYE CSeq unchanged (2)");
    }

    std::printf("\n=== %d/%d checks passed ===\n", g_checks - g_failures, g_checks);
    return g_failures ? 1 : 0;
}
