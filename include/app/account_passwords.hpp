#pragma once

#include "storage/application_repository.h"
#include "storage/secure_buffer.h"
#include "storage/vault.h"

#include <windows.h>
#include <string>

namespace SLink::app {

// 仅解密指定服务器实际保存的登录密码；私钥、私钥口令和 Agent 凭据不会返回。
storage::StorageResult<storage::SecureBuffer>
ReadAccountPassword(storage::ApplicationRepository& repository,
                    storage::Vault& vault,
                    const std::string& server_id);

void ShowAccountPasswordsDialog(HWND owner,
                                storage::ApplicationRepository& repository,
                                storage::Vault& vault);

} // namespace SLink::app
