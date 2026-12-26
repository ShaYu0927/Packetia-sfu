#ifndef PACKETIA_SERVICE_ACCOUNT_SERVICE_H_
#define PACKETIA_SERVICE_ACCOUNT_SERVICE_H_

#include "AccountOptions.h"
#include "AccountStore.h"
#include "PasswordHasher.h"

#include <memory>
#include <functional>
#include <shared_mutex>
#include <string_view>

namespace service::account
{

class AccountService
{
public:
    using Clock = std::function<int64_t()>; // Unix seconds; safe for concurrent callers.
    AccountService(AccountOptions options, std::shared_ptr<AccountStore> store,
                   std::shared_ptr<PasswordHasher> password_hasher, Clock clock = {});
    ~AccountService();

    AccountStatus Start();
    void Stop() noexcept;

    AccountResult<User> CreateAccount(const CreateAccountRequest& request);
    AccountResult<LoginResult> Login(const LoginRequest& request);

    /**
     * @brief 校验登录会话令牌并解析对应的账号身份。
     * @details 根据令牌摘要查找会话，检查账号状态、会话有效期、撤销状态和凭据版本。
     * @param token 登录时签发的原始会话令牌。HTTP 调用方传入提取后的 Bearer 令牌值。
     * @return 成功时返回用户 ID、会话 ID 和显示名称。失败时返回对应的 AccountError。
     */
    AccountResult<AccountIdentity> ResolveSession(std::string_view token);

    AccountResult<LoginResult> RenewSession(std::string_view token);
    AccountStatus Logout(std::string_view token);

private:
    AccountError CheckReadyLocked() const;

    const AccountOptions options_;
    const std::shared_ptr<AccountStore> store_;
    const std::shared_ptr<PasswordHasher> password_hasher_;
    const Clock clock_;
    std::string dummy_password_hash_;
    std::shared_mutex mutex_;
    bool started_ = false;
};

}

#endif // PACKETIA_SERVICE_ACCOUNT_SERVICE_H_
