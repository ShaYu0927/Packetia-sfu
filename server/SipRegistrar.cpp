#include "SipRegistrar.h"

#include <algorithm>
#include <charconv>
#include <cctype>

namespace server
{
namespace
{
constexpr uint32_t kMaxExpiresSeconds = 86400;

std::string_view Trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

std::optional<uint32_t> ParseNumber(std::string_view text)
{
    text = Trim(text);
    if (text.empty()) return std::nullopt;
    uint32_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return std::nullopt;
    return value;
}

struct Address
{
    std::string_view uri;
    std::string_view parameters;
};

std::optional<Address> ParseAddress(std::string_view header)
{
    header = Trim(header);
    const auto open = header.find('<');
    const auto close = header.find('>');
    Address address;
    if (open != header.npos)
    {
        if (close == header.npos || close <= open) return std::nullopt;
        address = {Trim(header.substr(open + 1, close - open - 1)), Trim(header.substr(close + 1))};
    }
    else
    {
        if (close != header.npos) return std::nullopt;
        const auto separator = header.find(';');
        address = {Trim(header.substr(0, separator)), separator == header.npos ? std::string_view{} : header.substr(separator)};
    }
    const auto colon = address.uri.find(':');
    if (colon == address.uri.npos || colon + 1 == address.uri.size() ||
        std::any_of(address.uri.begin(), address.uri.end(), [](unsigned char ch) {
            return ch <= ' ' || ch >= 127 || ch == '<' || ch == '>' || ch == ',' || ch == '"';
        }) || (!address.parameters.empty() && address.parameters.front() != ';') ||
        address.parameters.find(',') != header.npos) return std::nullopt;
    std::string scheme(address.uri.substr(0, colon));
    std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char ch) { return std::tolower(ch); });
    if (scheme != "sip" && scheme != "sips") return std::nullopt;
    return address;
}

std::string_view DeviceId(std::string_view to)
{
    const auto address = ParseAddress(to);
    if (!address) return {};
    const auto user = address->uri.substr(address->uri.find(':') + 1);
    const auto separator = user.find('@');
    if (separator == user.npos || separator + 1 == user.size()) return {};
    return user.substr(0, separator);
}

std::optional<uint32_t> ContactExpiry(std::string_view parameters, uint32_t fallback)
{
    std::optional<uint32_t> expires;
    while (!parameters.empty())
    {
        parameters.remove_prefix(1);
        const auto end = parameters.find(';');
        const auto parameter = Trim(parameters.substr(0, end));
        const auto equals = parameter.find('=');
        std::string name(Trim(parameter.substr(0, equals)));
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::tolower(ch); });
        if (name == "expires")
        {
            if (expires || equals == parameter.npos) return std::nullopt;
            expires = ParseNumber(parameter.substr(equals + 1));
            if (!expires) return std::nullopt;
        }
        parameters = end == parameters.npos ? std::string_view{} : parameters.substr(end);
    }
    return expires.value_or(fallback);
}

std::optional<uint32_t> RegisterCSeq(std::string_view text)
{
    text = Trim(text);
    const auto space = text.find_first_of(" \t");
    if (space == text.npos || Trim(text.substr(space)) != "REGISTER") return std::nullopt;
    const auto number = ParseNumber(text.substr(0, space));
    if (!number || *number >= (uint32_t{1} << 31)) return std::nullopt;
    return number;
}
}

SipRegistrar::Device::Device(const std::string& credential, const std::string& realm)
    : ha1(credential), digest(realm, 300, true)
{
}

SipRegistrar::SipRegistrar(const config::SipRegistrationOptions& options)
    : default_expires_seconds_(options.default_expires_seconds)
{
    for (const auto& [id, ha1] : options.users) devices_.try_emplace(id, ha1, options.realm);
}

sip::ApplicationResponse SipRegistrar::Register(const sip::ApplicationRequest& request)
{
    if (!request.headers || request.request_uri.empty()) return {400, "Bad Request"};
    const auto& headers = *request.headers;
    const auto to = headers.get_one("To");
    const auto id = DeviceId(to);
    const auto cseq = RegisterCSeq(headers.get_one("CSeq"));
    if (id.empty() || !cseq || request.call_id.empty()) return {400, "Bad Request"};

    const auto contacts = headers.get_all("Contact");
    const auto expires = headers.get_all("Expires");
    const auto authorization = headers.get_all("Authorization");
    if (contacts.size() > 1 || expires.size() > 1 || authorization.size() > 1) return {400, "Bad Request"};
    auto lifetime = expires.empty() ? std::optional<uint32_t>(default_expires_seconds_) : ParseNumber(expires.front());
    if (!lifetime) return {400, "Bad Request"};
    std::optional<Address> contact;
    const bool remove_all = !contacts.empty() && Trim(contacts.front()) == "*";
    if (remove_all && (expires.empty() || *lifetime != 0)) return {400, "Bad Request"};
    if (!contacts.empty() && !remove_all)
    {
        contact = ParseAddress(contacts.front());
        if (!contact) return {400, "Bad Request"};
        lifetime = ContactExpiry(contact->parameters, *lifetime);
        if (!lifetime) return {400, "Bad Request"};
    }

    std::lock_guard<std::mutex> guard(mutex_);
    const auto found = devices_.find(id);
    if (found == devices_.end()) return {403, "Forbidden"};
    auto& device = found->second;
    using service::auth::AuthError;
    const auto auth = authorization.empty() ? AuthError::Unauthenticated :
        device.digest.Verify({authorization.front(), "REGISTER", request.request_uri},
            [&](std::string_view username) -> std::optional<std::string> {
                if (username != id) return std::nullopt;
                return device.ha1;
            });
    if (auth != AuthError::None)
    {
        // A device can start a new registration after reconnecting with its nonce count reset.
        const auto challenge = device.digest.Challenge(auth == AuthError::ExpiredToken, /*renew_used_nonce=*/true);
        return {401, "Unauthorized", {{"WWW-Authenticate", challenge}}};
    }

    const auto now = Clock::now();
    if (device.binding && now >= device.binding->expires_at) device.binding.reset();
    if (!contacts.empty())
    {
        if (request.call_id == device.call_id && *cseq <= device.cseq) return {500, "Server Internal Error"};
        if (*lifetime > 0)
        {
            device.binding = Binding{std::string(contact->uri),
                now + std::chrono::seconds(std::min(*lifetime, kMaxExpiresSeconds))};
        }
        else if (remove_all || (device.binding && device.binding->contact == contact->uri))
        {
            device.binding.reset();
        }
        device.call_id = request.call_id;
        device.cseq = *cseq;
    }

    sip::ApplicationResponse response{200, "OK"};
    if (device.binding)
    {
        const auto seconds = std::chrono::ceil<std::chrono::seconds>(device.binding->expires_at - now).count();
        response.headers.push_back({"Contact", "<" + device.binding->contact + ">;expires=" + std::to_string(seconds)});
    }
    return response;
}
}
