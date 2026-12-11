#include "RtspDigestAuthenticator.h"

namespace service::auth
{
StaticRtspCredentialProvider::StaticRtspCredentialProvider(const RtspAuthOptions& options)
{
    options.Validate();
    for (const auto& user : options.users) users_.emplace(user.username, user);
}
std::optional<RtspCredential> StaticRtspCredentialProvider::Find(std::string_view username) const
{
    const auto found = users_.find(username);
    return found == users_.end() ? std::nullopt : std::optional<RtspCredential>(found->second);
}

RtspDigestAuthenticator::RtspDigestAuthenticator(std::shared_ptr<const IRtspCredentialProvider> credentials,
    std::string realm, uint32_t nonce_ttl_seconds, bool allow_legacy, Clock clock)
    : credentials_(std::move(credentials)), digest_(realm, nonce_ttl_seconds, allow_legacy, std::move(clock))
{
    RtspAuthOptions options;
    options.realm = std::move(realm);
    options.nonce_ttl_seconds = nonce_ttl_seconds;
    options.Validate();
}

std::string RtspDigestAuthenticator::Challenge(bool stale) const
{
    return digest_.Challenge(stale);
}

AuthResult RtspDigestAuthenticator::Authenticate(std::string_view, Audience) const
{
    // 禁止通过只含 token 的接口绕过方法和 URI 校验。
    return AuthResult::Failure(AuthError::InvalidToken);
}

AuthResult RtspDigestAuthenticator::Authenticate(const AuthRequest& request, Audience audience) const
{
    if (audience != Audience::Rtsp) return AuthResult::Failure(AuthError::WrongAudience);
    if (!credentials_) return AuthResult::Failure(AuthError::NotConfigured);
    std::optional<RtspCredential> user;
    const auto error = digest_.Verify(request, [&](std::string_view username) -> std::optional<std::string> {
        user = credentials_->Find(username);
        if (!user || user->username != username) return std::nullopt;
        return user->ha1;
    });
    if (error != AuthError::None) return AuthResult::Failure(error);
    AuthContext context;
    context.subject_id = user->username;
    context.issuer = digest_.Realm();
    context.audience = Audience::Rtsp;
    context.expires_at_unix_seconds = digest_.ExpiresAt();
    context.streams = std::move(user->streams);
    return AuthResult::Success(std::move(context));
}
}
