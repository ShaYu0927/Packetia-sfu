#include "DigestVerifier.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <map>
#include <stdexcept>

namespace service::auth
{
namespace
{
int64_t UnixSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string Lower(std::string value)
{
    for (auto& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}
std::string Hex(const unsigned char* data, std::size_t size)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) { result += digits[data[i] >> 4]; result += digits[data[i] & 15]; }
    return result;
}
std::string Md5(const std::string& text)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (EVP_Digest(text.data(), text.size(), digest, &size, EVP_md5(), nullptr) != 1 || size != 16) return {};
    return Hex(digest, size);
}
bool Parse(std::string_view header, std::map<std::string, std::string>& fields)
{
    if (header.size() > 8192) return false;
    for (unsigned char ch : header) if (ch < 32 && ch != '\t') return false;
    const auto space = header.find_first_of(" \t");
    if (space == header.npos || Lower(std::string(header.substr(0, space))) != "digest") return false;
    std::size_t pos = space;
    const auto skip = [&] { while (pos < header.size() && (header[pos] == ' ' || header[pos] == '\t')) ++pos; };
    while (pos < header.size())
    {
        skip();
        const auto begin = pos;
        while (pos < header.size() && ((header[pos] >= 'a' && header[pos] <= 'z') ||
               (header[pos] >= 'A' && header[pos] <= 'Z') || header[pos] == '_')) ++pos;
        if (pos == begin) return false;
        auto key = Lower(std::string(header.substr(begin, pos - begin)));
        skip();
        if (pos == header.size() || header[pos++] != '=') return false;
        skip();
        std::string value;
        if (pos < header.size() && header[pos] == '"')
        {
            ++pos;
            bool closed = false;
            while (pos < header.size())
            {
                char ch = header[pos++];
                if (ch == '"') { closed = true; break; }
                if (ch == '\\') { if (pos == header.size()) return false; ch = header[pos++]; }
                value += ch;
            }
            if (!closed) return false;
        }
        else
        {
            const auto start = pos;
            while (pos < header.size() && header[pos] != ',' && header[pos] != ' ' && header[pos] != '\t') ++pos;
            value = std::string(header.substr(start, pos - start));
        }
        if (value.empty() || fields.size() >= 16 || !fields.emplace(std::move(key), std::move(value)).second) return false;
        skip();
        if (pos == header.size()) break;
        if (header[pos++] != ',') return false;
        skip();
        if (pos == header.size()) return false;
    }
    return !fields.empty();
}
}

DigestVerifier::DigestVerifier(std::string realm, uint32_t nonce_ttl_seconds, bool allow_legacy, Clock clock)
    : realm_(std::move(realm)), ttl_(nonce_ttl_seconds), allow_legacy_(allow_legacy),
      clock_(clock ? std::move(clock) : Clock{UnixSeconds})
{
}

std::string DigestVerifier::Challenge(bool stale, bool renew_used_nonce) const
{
    const auto now = clock_();
    if (nonce_.empty() || stale || legacy_used_ || (renew_used_nonce && last_nc_) ||
        now < issued_at_ || now - issued_at_ >= ttl_)
    {
        unsigned char bytes[32];
        if (RAND_bytes(bytes, sizeof(bytes)) != 1) throw std::runtime_error("Digest nonce generation failed");
        nonce_ = Hex(bytes, sizeof(bytes));
        issued_at_ = now; last_nc_ = 0; legacy_used_ = false;
    }
    return "Digest realm=\"" + realm_ + "\", nonce=\"" + nonce_ +
        "\", algorithm=MD5, qop=\"auth\"" + (stale ? ", stale=true" : "");
}

AuthError DigestVerifier::Verify(const AuthRequest& request, const Ha1Lookup& lookup) const
{
    std::map<std::string, std::string> fields;
    if (request.method.empty() || request.uri.empty() || !Parse(request.credential, fields)) return AuthError::InvalidToken;
    for (const auto* name : {"username", "realm", "nonce", "uri", "response"})
        if (!fields.count(name)) return AuthError::InvalidToken;
    if (fields["realm"] != realm_ || fields["uri"] != request.uri || nonce_.empty() || fields["nonce"] != nonce_ ||
        (fields.count("algorithm") && Lower(fields["algorithm"]) != "md5") || fields.count("userhash")) return AuthError::InvalidToken;
    const auto now = clock_();
    if (now < issued_at_ || now - issued_at_ >= ttl_ || legacy_used_)
        return AuthError::ExpiredToken;
    uint32_t nc = 0;
    const bool qop = fields.count("qop") != 0;
    if (qop)
    {
        if (fields["qop"] != "auth" || !fields.count("cnonce") || fields["cnonce"].size() > 256 ||
            !fields.count("nc") || fields["nc"].size() != 8) return AuthError::InvalidToken;
        const auto& text = fields["nc"];
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), nc, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || nc <= last_nc_) return AuthError::InvalidToken;
    }
    else if (!allow_legacy_ || fields.count("cnonce") || fields.count("nc") || last_nc_) return AuthError::InvalidToken;
    const auto ha1 = lookup(fields["username"]);
    if (!ha1 || ha1->size() != 32) return AuthError::InvalidToken;
    const auto ha2 = Md5(std::string(request.method) + ":" + std::string(request.uri));
    if (ha2.empty()) return AuthError::NotConfigured;
    auto input = *ha1 + ":" + nonce_ + ":";
    if (qop) input += fields["nc"] + ":" + fields["cnonce"] + ":auth:";
    const auto expected = Md5(input + ha2);
    const auto response = Lower(fields["response"]);
    if (expected.empty() || response.size() != expected.size() ||
        CRYPTO_memcmp(expected.data(), response.data(), expected.size()) != 0) return AuthError::InvalidToken;
    // 仅校验成功后推进重放状态，错误请求不能消耗正确客户端的 nc。
    if (qop) last_nc_ = nc; else legacy_used_ = true;
    return AuthError::None;
}
}
