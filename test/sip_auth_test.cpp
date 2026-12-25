// Host tests for the portable digest code (main/src/sip_auth.cpp): published
// vectors, then challenge headers a hostile or broken server could send.
#include "sip_auth.hpp"

#include <cstdio>
#include <cstring>
#include <string>

using namespace SipAuth;

static int g_failures = 0, g_checks = 0;
static void check(bool ok, const char *what)
{
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %s %s\n", ok ? "ok:  " : "FAIL:", what);
}

static std::string md5(const std::string &s)
{
    char out[33];
    md5Hex(s.data(), s.size(), out);
    return out;
}

static std::string resp(const std::string &headers)
{
    return "SIP/2.0 401 Unauthorized\r\nCSeq: 1 REGISTER\r\n" + headers + "\r\n";
}

static Parse parse(const std::string &headers, Challenge &ch)
{
    static char scratch[kMaxHeader];
    std::string raw = resp(headers);
    return findChallenge(raw.data(), raw.size(), "WWW-Authenticate", ch, scratch);
}

static Parse parse(const std::string &headers) { Challenge ch; return parse(headers, ch); }

static Verdict feed(Session &s, const std::string &headers, int code = 401)
{
    std::string raw = resp(headers);
    return s.onChallenge(raw.data(), raw.size(), code);
}

static bool has(const char *hay, const char *needle) { return std::strstr(hay, needle) != nullptr; }

int main()
{
    std::printf("[MD5: RFC 1321 A.5 and block-boundary lengths]\n");
    check(md5("") == "d41d8cd98f00b204e9800998ecf8427e", "empty");
    check(md5("a") == "0cc175b9c0f1b6a831c399e269772661", "a");
    check(md5("abc") == "900150983cd24fb0d6963f7d28e17f72", "abc");
    check(md5("message digest") == "f96b697d7cb7938d525a2f31aaf161d0", "message digest");
    check(md5("abcdefghijklmnopqrstuvwxyz") == "c3fcd3d76192e4007dfb496cca67e13b", "a-z");
    check(md5("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") ==
              "d174ab98d277d9f5a5611c2c9f419d9f", "62 bytes");
    check(md5("1234567890123456789012345678901234567890123456789012345678901234567890"
              "1234567890") == "57edf4a22be3c955ac49da2e2107b67a", "80 bytes");

    std::printf("[RFC 2617 3.5]\n");
    char r[33];
    computeResponse("Mufasa", "testrealm@host.com", "Circle Of Life", "GET", "/dir/index.html",
                    "dcd98b7102dd2f0e8b11d0f600bfb0c093", "00000001", "0a4f113b", true, r);
    check(!std::strcmp(r, "6629fae49393a05397450978507c4ef1"), "qop=auth response");

    std::printf("[RFC 7616 3.9.1, MD5]\n");
    computeResponse("Mufasa", "http-auth@example.org", "Circle of Life", "GET", "/dir/index.html",
                    "7ypf/xlj9XXwfDPEoM4URrv/xwf94BcCAzFZH4GiTo0v", "00000001",
                    "f2/wE4q74E6zIJEtWaHKaf5wv/H5QzzpXusqGemxURZJ", true, r);
    check(!std::strcmp(r, "8ca523f5e9506fed4657c9700eebdbec"), "qop=auth response");

    std::printf("[no qop: RFC 2069 2.4 with its errata 749 response]\n");
    computeResponse("Mufasa", "testrealm@host.com", "CircleOfLife", "GET", "/dir/index.html",
                    "dcd98b7102dd2f0e8b11d0f600bfb0c093", "", "", false, r);
    check(!std::strcmp(r, "1949323746fe6a43ef61f9606e7febea"), "legacy response");

    std::printf("[challenges that must parse]\n");
    Challenge ch;
    check(parse("WWW-Authenticate: Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
                "nonce=\"abc\", opaque=\"op\"\r\n", ch) == Parse::Ok, "RFC 2617 shape");
    check(!std::strcmp(ch.realm, "testrealm@host.com") && !std::strcmp(ch.nonce, "abc") &&
              !std::strcmp(ch.opaque, "op") && ch.qopAuth && !ch.stale, "fields extracted");
    check(parse("www-authenticate :\tdIgEsT NONCE=\"a,b=c\",Realm=\"\",STALE=TRUE,algorithm=md5\r\n", ch) ==
              Parse::Ok, "odd case, spacing and order");
    check(!std::strcmp(ch.nonce, "a,b=c") && ch.stale && !ch.qopAuth, "quoted comma kept; stale; no qop");
    check(parse("WWW-Authenticate: Digest realm=\"r\",\r\n nonce=\"folded\"\r\n", ch) == Parse::Ok &&
              !std::strcmp(ch.nonce, "folded"), "folded header");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"sha\", algorithm=SHA-256\r\n"
                "WWW-Authenticate: Digest realm=\"r\", nonce=\"md5\", algorithm=MD5\r\n", ch) == Parse::Ok &&
              !std::strcmp(ch.nonce, "md5"), "SHA-256 offered first: the MD5 one is picked");
    check(parse("WWW-Authenticate: Digest realm=\"a\\\"b\", nonce=\"n\"\r\n", ch) == Parse::Ok &&
              !std::strcmp(ch.realm, "a\\\"b"), "escaped quote kept as sent");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"" + std::string(kMaxNonce - 1, 'n') + "\"\r\n") ==
              Parse::Ok, "nonce at the limit");

    std::printf("[challenges that must be refused]\n");
    check(parse("") == Parse::Absent, "no header");
    check(parse("Proxy-Authenticate: Digest realm=\"r\", nonce=\"n\"\r\n") == Parse::Absent, "wrong header for a 401");
    check(parse("\r\nWWW-Authenticate: Digest realm=\"r\", nonce=\"n\"\r\n") == Parse::Absent, "text in the body");
    check(parse("WWW-Authenticate: Basic realm=\"r\"\r\n") == Parse::Unsupported, "Basic");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", algorithm=SHA-256\r\n") == Parse::Unsupported, "SHA-256 only");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", algorithm=MD5-sess\r\n") == Parse::Unsupported, "MD5-sess");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", qop=\"auth-int\"\r\n") == Parse::Unsupported, "auth-int only");
    const char *bad[] = {
        "Digest", "DigestX realm=\"r\", nonce=\"n\"", "Digest realm=\"r\"", "Digest nonce=\"n\"",
        "Digest realm=\"r\", nonce=\"\"", "Digest realm=\"r\", nonce=\"n", "Digest realm=\"r\", nonce=\"n\\",
        "Digest realm=\"r\", nonce=\"n\\\"", "Digest realm=\"r\", nonce", "Digest realm=\"r\", nonce=",
        "Digest realm=\"r\", =\"n\"", "Digest realm=\"r\" nonce=\"n\"", "Digest realm=\"r\", nonce=\"n\"x",
        "Digest realm=\"r\", nonce=n\\", "Digest realm=\"r\", nonce=\"a\", nonce=\"b\"",
        "Digest realm=\"r\", nonce=\"a\rEvil: 1\"", "Digest realm=\"r\", nonce=\"a\x01\"", "", "=\"\",,,=",
    };
    for (const char *b : bad) {
        Parse p = parse(std::string("WWW-Authenticate: ") + b + "\r\n");
        std::string what = std::string("refused: ") + b;
        for (char &c : what) if ((unsigned char)c < 0x20) c = '?';
        check(p == Parse::Malformed || p == Parse::Unsupported, what.c_str());
    }
    check(parse(std::string("WWW-Authenticate: Digest realm=\"r\", nonce=\"a\0b\"\r\n", 49)) != Parse::Ok, "NUL byte");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"" + std::string(kMaxNonce, 'n') + "\"\r\n") ==
              Parse::Malformed, "nonce one over the limit is refused, not truncated");
    check(parse("WWW-Authenticate: Digest realm=\"" + std::string(kMaxRealm, 'r') + "\", nonce=\"n\"\r\n") ==
              Parse::Malformed, "realm one over the limit");
    check(parse("WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", x=\"" + std::string(5000, 'x') + "\"\r\n") ==
              Parse::Malformed, "header over the limit");
    {
        // Every truncation of a valid response: must not read past the end
        // (buffer is exactly sized) and must never yield a different nonce.
        std::string raw = resp("WWW-Authenticate: Digest realm=\"r\", nonce=\"nonce\", qop=\"auth\"\r\n");
        bool ok = true;
        static char scratch[kMaxHeader];
        for (size_t n = 0; n < raw.size(); ++n) {
            char *exact = new char[n + 1];
            std::memcpy(exact, raw.data(), n);
            Challenge c;
            if (findChallenge(exact, n, "WWW-Authenticate", c, scratch) == Parse::Ok) ok = ok && !std::strcmp(c.nonce, "nonce");
            delete[] exact;
        }
        check(ok, "every truncation handled");
    }

    std::printf("[retry policy and credentials]\n");
    const uint8_t rnd[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 255};
    char line[kAuthLineMax];
    const std::string c1 = "WWW-Authenticate: Digest realm=\"r\", nonce=\"n1\", qop=\"auth\", opaque=\"o\"\r\n";
    {
        Session s;
        check(feed(s, c1) == Verdict::NoCredentials, "no secret");
        check(!s.setCredentials("a\"b", "x") && !s.setCredentials("a\r\nb", "x") &&
                  !s.setCredentials("", "x") && !s.setCredentials(std::string(200, 'u').c_str(), "x") &&
                  !s.setCredentials("u", std::string(500, 'p').c_str()), "unusable credentials refused");
        check(s.setCredentials("u", "p"), "credentials set");
        s.begin();
        check(feed(s, c1) == Verdict::Retry, "first challenge: retry");
        check(s.authorize("REGISTER", "sip:h", rnd, line, sizeof(line)), "authorize");
        check(has(line, "Authorization: Digest username=\"u\", realm=\"r\", nonce=\"n1\", uri=\"sip:h\", response=\""),
              "credential layout");
        check(has(line, "qop=auth, nc=00000001, cnonce=\"000102030405060708090a0b0c0d0eff\""), "qop, nc, cnonce");
        check(has(line, "opaque=\"o\"") && !has(line, "algorithm"), "opaque echoed; algorithm only if offered");
        check(line[std::strlen(line) - 1] == '\n', "ends with CRLF");
        check(feed(s, c1) == Verdict::Rejected, "same nonce again: rejected");
        check(feed(s, "WWW-Authenticate: Digest realm=\"r\", nonce=\"n1\", stale=true\r\n") == Verdict::Rejected,
              "stale=true with the same nonce: rejected");
        s.begin();
        check(feed(s, c1) == Verdict::Retry && s.authorize("REGISTER", "sip:h", rnd, line, sizeof(line)) &&
                  has(line, "nc=00000002"), "server reissues the nonce later: nc=2");
        s.begin();
        check(feed(s, "Proxy-Authenticate: Digest realm=\"r\", nonce=\"n9\"\r\n", 407) == Verdict::Retry &&
                  s.authorize("INVITE", "sip:h", rnd, line, sizeof(line)) &&
                  std::strncmp(line, "Proxy-Authorization: ", 21) == 0 && !has(line, "qop") &&
                  !has(line, "nc=") && !has(line, "cnonce"), "407, no qop: legacy form");
        char tiny[64];
        check(!s.authorize("INVITE", "sip:h", rnd, tiny, sizeof(tiny)) && tiny[0] == '\0', "short buffer: fails, not truncated");
        s.begin();
        check(feed(s, "WWW-Authenticate: Basic realm=\"r\"\r\n") == Verdict::Unanswerable, "Basic: unanswerable");
        check(!s.authorize("REGISTER", "sip:h", rnd, line, sizeof(line)), "and nothing to authorize with");
    }

    std::printf("[CSeq matching]\n");
    check(cseqMatches("CSeq: 2 REGISTER", 2, "REGISTER"), "match");
    check(cseqMatches("cseq:  2  REGISTER", 2, "REGISTER"), "extra spaces");
    check(!cseqMatches("CSeq: 1 REGISTER", 2, "REGISTER"), "older");
    check(!cseqMatches("CSeq: 2 INVITE", 2, "REGISTER"), "other method");
    check(!cseqMatches("CSeq: 2 REGISTERX", 2, "REGISTER"), "longer method");
    check(!cseqMatches("CSeq: 4294967298 REGISTER", 2, "REGISTER"), "overflow does not wrap");
    check(!cseqMatches("", 0, "REGISTER") && !cseqMatches("CSeq:", 0, "REGISTER"), "empty");

    std::printf("\n=== %d/%d checks passed ===\n", g_checks - g_failures, g_checks);
    return g_failures ? 1 : 0;
}
