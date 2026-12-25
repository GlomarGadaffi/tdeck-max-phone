#include "sip_auth.hpp"

#include <cstdio>
#include <cstring>

namespace SipAuth
{

// ── MD5 (RFC 1321) ───────────────────────────────────────────────────────
// Carried here because it has to build on the host too. MD5 is what the
// digest scheme specifies; do not use it for anything else.
namespace
{

class Md5
{
public:
    void update(const char *data, size_t len)
    {
        for (size_t i = 0; i < len; ++i) {
            _block[_total++ % 64] = static_cast<uint8_t>(data[i]);
            if (_total % 64 == 0) transform();
        }
    }
    void update(const char *s) { update(s, std::strlen(s)); }

    void finishHex(char out[33])
    {
        const uint64_t bits = _total * 8;
        update("\x80", 1);
        while (_total % 64 != 56) update("\0", 1);
        for (int i = 0; i < 8; ++i) {
            const char b = static_cast<char>((bits >> (8 * i)) & 0xFF);
            update(&b, 1);
        }
        static const char kHex[] = "0123456789abcdef";
        for (int i = 0; i < 16; ++i) {
            const uint8_t b = static_cast<uint8_t>(_s[i / 4] >> (8 * (i % 4)));
            out[2 * i] = kHex[b >> 4];
            out[2 * i + 1] = kHex[b & 0x0F];
        }
        out[32] = '\0';
    }

private:
    void transform()
    {
        // floor(2^32 * abs(sin(i + 1))), RFC 1321 3.4.
        static const uint32_t K[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        static const uint8_t R[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};

        uint32_t w[16];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t)_block[4 * i] | (uint32_t)_block[4 * i + 1] << 8 |
                   (uint32_t)_block[4 * i + 2] << 16 | (uint32_t)_block[4 * i + 3] << 24;
        }
        uint32_t a = _s[0], b = _s[1], c = _s[2], d = _s[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16)      { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) % 16; }
            else             { f = c ^ (b | ~d);       g = (7 * i) % 16; }
            const uint32_t x = a + f + K[i] + w[g];
            const int r = R[i / 16][i % 4];
            a = d;
            d = c;
            c = b;
            b += (x << r) | (x >> (32 - r));
        }
        _s[0] += a;
        _s[1] += b;
        _s[2] += c;
        _s[3] += d;
    }

    uint32_t _s[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint8_t _block[64] = {};
    uint64_t _total = 0;   // bytes
};

// ── challenge parsing ────────────────────────────────────────────────────
bool isWs(char c) { return c == ' ' || c == '\t'; }
bool isCtl(char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7F; }
char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

bool iequals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

bool isTokenChar(char c)
{
    return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z') ||
           (c != '\0' && std::strchr("!#$%&'*+-.^_`|~", c) != nullptr);
}

template <size_t N>
bool copyValue(std::string_view v, char (&dst)[N])
{
    if (v.size() >= N) return false;
    std::memcpy(dst, v.data(), v.size());
    dst[v.size()] = '\0';
    return true;
}

bool listHasAuth(std::string_view list)
{
    size_t i = 0;
    while (i < list.size()) {
        size_t s = i;
        while (i < list.size() && list[i] != ',' && !isWs(list[i])) ++i;
        if (iequals(list.substr(s, i - s), "auth")) return true;
        ++i;
    }
    return false;
}

// Reads one parameter value at v[i], quoted or bare, and advances i past it.
// Backslash escapes stay as sent: the digest is defined over the quoted
// string's contents unmodified, and we echo it back unmodified too.
bool readValue(std::string_view v, size_t &i, std::string_view &out)
{
    if (i < v.size() && v[i] == '"') {
        const size_t s = ++i;
        while (i < v.size() && v[i] != '"') i += (v[i] == '\\') ? 2 : 1;
        if (i >= v.size()) return false;   // unterminated
        out = v.substr(s, i - s);
        ++i;
        return true;
    }
    const size_t s = i;
    while (i < v.size() && v[i] != ',' && !isWs(v[i])) {
        // Neither could be echoed back inside quotes.
        if (v[i] == '"' || v[i] == '\\') return false;
        ++i;
    }
    out = v.substr(s, i - s);
    return !out.empty();
}

Parse parseValue(std::string_view v, Challenge &out)
{
    out = Challenge{};
    for (char c : v)
        if (isCtl(c)) return Parse::Malformed;

    size_t i = 0;
    while (i < v.size() && isWs(v[i])) ++i;
    const size_t s = i;
    while (i < v.size() && isTokenChar(v[i])) ++i;
    if (!iequals(v.substr(s, i - s), "Digest")) return Parse::Unsupported;
    if (i >= v.size() || !isWs(v[i])) return Parse::Malformed;

    bool haveRealm = false, haveNonce = false, haveQop = false, supported = true;
    while (true) {
        while (i < v.size() && (isWs(v[i]) || v[i] == ',')) ++i;
        if (i >= v.size()) break;

        const size_t n = i;
        while (i < v.size() && isTokenChar(v[i])) ++i;
        const std::string_view name = v.substr(n, i - n);
        while (i < v.size() && isWs(v[i])) ++i;
        if (name.empty() || i >= v.size() || v[i] != '=') return Parse::Malformed;
        ++i;
        while (i < v.size() && isWs(v[i])) ++i;

        std::string_view value;
        if (!readValue(v, i, value)) return Parse::Malformed;
        while (i < v.size() && isWs(v[i])) ++i;
        if (i < v.size() && v[i] != ',') return Parse::Malformed;

        if (iequals(name, "realm")) {
            if (haveRealm || !copyValue(value, out.realm)) return Parse::Malformed;
            haveRealm = true;
        } else if (iequals(name, "nonce")) {
            if (haveNonce || value.empty() || !copyValue(value, out.nonce)) return Parse::Malformed;
            haveNonce = true;
        } else if (iequals(name, "opaque")) {
            if (out.hasOpaque || !copyValue(value, out.opaque)) return Parse::Malformed;
            out.hasOpaque = true;
        } else if (iequals(name, "algorithm")) {
            if (out.hasAlgorithm) return Parse::Malformed;
            out.hasAlgorithm = true;
            supported = supported && iequals(value, "MD5");
        } else if (iequals(name, "qop")) {
            if (haveQop) return Parse::Malformed;
            haveQop = true;
            out.qopAuth = listHasAuth(value);
            supported = supported && (out.qopAuth || value.empty());
        } else if (iequals(name, "stale")) {
            out.stale = iequals(value, "true");
        }
        // domain, charset, userhash and anything unknown: ignored.
    }
    if (!haveRealm || !haveNonce) return Parse::Malformed;
    return supported ? Parse::Ok : Parse::Unsupported;
}

}  // namespace

void md5Hex(const char *data, size_t len, char out[33])
{
    Md5 md;
    md.update(data, len);
    md.finishHex(out);
}

void computeResponse(const char *user, const char *realm, const char *secret,
                     const char *method, const char *uri, const char *nonce,
                     const char *nc, const char *cnonce, bool qopAuth, char out[33])
{
    char ha1[33], ha2[33];
    Md5 a1;
    a1.update(user);
    a1.update(":");
    a1.update(realm);
    a1.update(":");
    a1.update(secret);
    a1.finishHex(ha1);

    Md5 a2;
    a2.update(method);
    a2.update(":");
    a2.update(uri);
    a2.finishHex(ha2);

    Md5 r;
    r.update(ha1);
    r.update(":");
    r.update(nonce);
    if (qopAuth) {
        r.update(":");
        r.update(nc);
        r.update(":");
        r.update(cnonce);
        r.update(":auth");
    }
    r.update(":");
    r.update(ha2);
    r.finishHex(out);
}

Parse findChallenge(const char *raw, size_t len, const char *headerName,
                    Challenge &out, char (&scratch)[kMaxHeader])
{
    const std::string_view msg(raw, len);
    Parse result = Parse::Absent;

    // Takes the next CRLF- (or LF-) terminated line. An unterminated last
    // line means a truncated datagram and is not looked at.
    size_t pos = 0;
    auto nextLine = [&](std::string_view &line) {
        const size_t e = msg.find('\n', pos);
        if (e == std::string_view::npos) return false;
        line = msg.substr(pos, e - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = e + 1;
        return true;
    };

    std::string_view line;
    if (!nextLine(line)) return result;   // status line
    while (nextLine(line) && !line.empty()) {
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::string_view name = line.substr(0, colon);
        while (!name.empty() && isWs(name.back())) name.remove_suffix(1);
        if (!iequals(name, headerName)) continue;

        // Copy the value out, joining any folded continuation lines.
        size_t used = 0;
        bool fits = true;
        std::string_view part = line.substr(colon + 1);
        while (true) {
            if (part.size() > sizeof(scratch) - used) fits = false;
            if (fits) {
                std::memcpy(scratch + used, part.data(), part.size());
                used += part.size();
            }
            if (pos >= msg.size() || !isWs(msg[pos]) || !nextLine(part)) break;
        }
        result = fits ? parseValue(std::string_view(scratch, used), out) : Parse::Malformed;
        if (result == Parse::Ok) return result;
    }
    return result;
}

bool cseqMatches(std::string_view cseq, uint32_t num, const char *method)
{
    const size_t colon = cseq.find(':');
    size_t i = (colon == std::string_view::npos) ? 0 : colon + 1;
    while (i < cseq.size() && isWs(cseq[i])) ++i;

    const size_t digits = i;
    uint64_t value = 0;
    while (i < cseq.size() && cseq[i] >= '0' && cseq[i] <= '9') {
        value = value * 10 + static_cast<uint64_t>(cseq[i++] - '0');
        if (value > UINT32_MAX) return false;
    }
    if (i == digits || value != num) return false;
    while (i < cseq.size() && isWs(cseq[i])) ++i;
    std::string_view m = cseq.substr(i);
    while (!m.empty() && isWs(m.back())) m.remove_suffix(1);
    return m == method;   // methods are case-sensitive
}

// ── Session ──────────────────────────────────────────────────────────────
bool Session::setCredentials(const char *user, const char *secret)
{
    const std::string_view u(user), p(secret);
    if (u.empty() || u.size() >= sizeof(_user) || p.size() >= sizeof(_secret)) return false;
    for (char c : u)
        if (isCtl(c) || c == '"' || c == '\\') return false;
    copyValue(u, _user);
    copyValue(p, _secret);
    return true;
}

Verdict Session::onChallenge(const char *raw, size_t len, int code)
{
    _ready = false;
    if (_secret[0] == '\0') return Verdict::NoCredentials;

    std::memcpy(_prevNonce, _ch.nonce, sizeof(_prevNonce));
    _proxy = (code == 407);
    const char *name = _proxy ? "Proxy-Authenticate" : "WWW-Authenticate";
    if (findChallenge(raw, len, name, _ch, _scratch) != Parse::Ok) {
        _ch.nonce[0] = '\0';
        return Verdict::Unanswerable;
    }

    const bool sameNonce = std::strcmp(_prevNonce, _ch.nonce) == 0;
    if (!sameNonce) _nc = 0;
    if (_retries > 0 && (_retries > 1 || !_ch.stale || sameNonce)) return Verdict::Rejected;
    ++_retries;
    _ready = true;
    return Verdict::Retry;
}

bool Session::authorize(const char *method, const char *uri, const uint8_t random[16],
                        char *out, size_t outLen)
{
    if (outLen == 0) return false;
    out[0] = '\0';
    if (!_ready) return false;

    static const char kHex[] = "0123456789abcdef";
    char cnonce[33];
    for (int i = 0; i < 16; ++i) {
        cnonce[2 * i] = kHex[random[i] >> 4];
        cnonce[2 * i + 1] = kHex[random[i] & 0x0F];
    }
    cnonce[32] = '\0';
    char nc[9];
    std::snprintf(nc, sizeof(nc), "%08lx", static_cast<unsigned long>(++_nc));

    char response[33];
    computeResponse(_user, _ch.realm, _secret, method, uri, _ch.nonce, nc, cnonce,
                    _ch.qopAuth, response);

    char qop[80] = "";
    if (_ch.qopAuth)
        std::snprintf(qop, sizeof(qop), ", qop=auth, nc=%s, cnonce=\"%s\"", nc, cnonce);
    const int n = std::snprintf(out, outLen,
        "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"%s%s%s%s%s\r\n",
        _proxy ? "Proxy-Authorization" : "Authorization",
        _user, _ch.realm, _ch.nonce, uri, response,
        _ch.hasAlgorithm ? ", algorithm=MD5" : "", qop,
        _ch.hasOpaque ? ", opaque=\"" : "", _ch.opaque, _ch.hasOpaque ? "\"" : "");
    if (n < 0 || static_cast<size_t>(n) >= outLen) {
        out[0] = '\0';
        return false;
    }
    return true;
}

}  // namespace SipAuth
