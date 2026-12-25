#ifndef SIP_AUTH_HPP
#define SIP_AUTH_HPP

// Client side of SIP digest authentication (RFC 3261 22, RFC 2617/7616):
// MD5, qop=auth or no qop. Answers a 401 (WWW-Authenticate) or 407
// (Proxy-Authenticate) challenge. See #28.
//
// Portable (no ESP-IDF headers), no heap, fixed buffers: the real code is
// what test/sip_auth_test.cpp runs. The challenge is untrusted input off a UDP
// socket, so anything malformed or oversized is refused, never truncated.
//
// Not supported, and refused rather than guessed at: SHA-256 (RFC 8760),
// MD5-sess, qop=auth-int.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SipAuth
{

// Buffer sizes, all including the terminating NUL.
constexpr size_t kMaxRealm = 128;
constexpr size_t kMaxNonce = 256;
constexpr size_t kMaxOpaque = 256;
constexpr size_t kMaxUser = 64;
constexpr size_t kMaxSecret = 128;
constexpr size_t kMaxHeader = 1024;     // one unfolded challenge header value
constexpr size_t kAuthLineMax = 1152;   // one finished credential header line

struct Challenge
{
    char realm[kMaxRealm];
    char nonce[kMaxNonce];
    char opaque[kMaxOpaque];
    bool hasOpaque;
    bool hasAlgorithm;   // echo algorithm= only if the server sent it
    bool qopAuth;        // false: the challenge had no qop (RFC 2069 form)
    bool stale;
};

enum class Parse { Ok, Absent, Unsupported, Malformed };

// Lowercase hex MD5.
void md5Hex(const char *data, size_t len, char out[33]);

// The digest "response" value. `nc` and `cnonce` are ignored when !qopAuth.
void computeResponse(const char *user, const char *realm, const char *secret,
                     const char *method, const char *uri, const char *nonce,
                     const char *nc, const char *cnonce, bool qopAuth, char out[33]);

// Find the first `headerName` challenge in a raw SIP response that we can
// answer. A server may send several (RFC 8760 lists SHA-256 before MD5).
// `scratch` holds the unfolded header value.
Parse findChallenge(const char *raw, size_t len, const char *headerName,
                    Challenge &out, char (&scratch)[kMaxHeader]);

// True if a CSeq header (line or bare value) is exactly `num method`.
bool cseqMatches(std::string_view cseq, uint32_t num, const char *method);

enum class Verdict
{
    Retry,           // send the request again with authorize()'s header
    Rejected,        // our credentials were refused: stop
    NoCredentials,   // challenged, but no secret is configured
    Unanswerable,    // no challenge we can parse or support
};

// Credentials plus challenge state, shared by all of one UAC's requests so
// the nonce count stays right when the server hands out the same nonce twice.
class Session
{
public:
    // False (nothing changed) if either value does not fit or `user` cannot
    // go in a quoted string. An empty secret is valid: "none configured".
    bool setCredentials(const char *user, const char *secret);

    // Call before each new REGISTER or INVITE attempt.
    void begin() { _retries = 0; }

    // Decide what to do with a 401/407 that answers our current request.
    // One retry per attempt, plus one more if the server says only the nonce
    // was stale and supplies a different one.
    Verdict onChallenge(const char *raw, size_t len, int code);

    // After Verdict::Retry: write the complete "Authorization: ...\r\n" (or
    // "Proxy-Authorization: ...") line. `uri` must be the Request-URI exactly
    // as sent. `random` must come from a cryptographic source. On failure
    // returns false and leaves `out` empty.
    bool authorize(const char *method, const char *uri, const uint8_t random[16],
                   char *out, size_t outLen);

private:
    char _user[kMaxUser] = {};
    char _secret[kMaxSecret] = {};
    char _scratch[kMaxHeader] = {};
    char _prevNonce[kMaxNonce] = {};
    Challenge _ch = {};
    uint32_t _nc = 0;        // times _ch.nonce has been used
    int _retries = 0;
    bool _ready = false;     // _ch holds an answerable challenge
    bool _proxy = false;
};

}  // namespace SipAuth

#endif // SIP_AUTH_HPP
