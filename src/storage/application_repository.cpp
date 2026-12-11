// 非敏感领域对象到 StateStore 键值记录的序列化层。Schema 只面向当前开发版本，
// 不执行旧版数据库迁移。
#include "storage/application_repository.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>

namespace SLink::storage
{
namespace
{

constexpr std::string_view sKSchemaNamespace = "schema";
constexpr std::string_view sKSchemaVersionKey = "application";
constexpr std::string_view sKServerGroupsNamespace = "server_groups";
constexpr std::string_view sKServerProfilesNamespace = "server_profiles";
constexpr std::string_view sKSettingsNamespace = "settings";
constexpr std::string_view sKEditorRecoveryNamespace = "editor_recovery";
constexpr std::string_view sKTransferRecoveryNamespace = "transfer_recovery";
constexpr std::string_view sKPortForwardsNamespace = "port_forwards";
constexpr std::string_view sKFirewallRulesNamespace = "firewall_rules";
constexpr std::size_t nKMaximumIdBytes = 128;
constexpr std::size_t nKMaximumTextBytes = 64 * 1024;
constexpr std::size_t nKMaximumRecordBytes = 256 * 1024;

StorageStatus Invalid(std::wstring sMessage)
{
    return StorageStatus::Error(StorageErrc::invalid_argument, std::move(sMessage));
}

bool IsValidId(std::string_view sId)
{
    if (sId.empty() || sId.size() > nKMaximumIdBytes)
    {
        return false;
    }
    return std::ranges::all_of(sId,
                               [](unsigned char nValue)
                               {
                                   return std::isalnum(nValue) || nValue == '-' || nValue == '_' || nValue == '.';
                               });
}

bool IsValidText(std::string_view sValue, bool bAllowEmpty = true)
{
    return (bAllowEmpty || !sValue.empty()) && sValue.size() <= nKMaximumTextBytes &&
           sValue.find('\0') == std::string_view::npos;
}

bool IsSafeRelativeCachePath(std::string_view sValue)
{
    if (!IsValidText(sValue, false))
    {
        return false;
    }
    std::filesystem::path sPath{std::string(sValue)};
    if (sPath.is_absolute() || sPath.has_root_path())
    {
        return false;
    }
    for (const auto &tPart : sPath)
    {
        if (tPart == ".." || tPart == ".")
        {
            return false;
        }
    }
    return sPath.filename() == sPath && !sPath.filename().empty();
}

bool LooksSensitiveSettingKey(std::string_view sKey)
{
    std::string sLowered(sKey);
    std::ranges::transform(sLowered,
                           sLowered.begin(),
                           [](unsigned char nValue)
                           {
                               return static_cast<char>(std::tolower(nValue));
                           });
    constexpr std::array arSensitive{
        "password", "passphrase", "private_key", "private-key", "secret", "token", "credential"};
    return std::ranges::any_of(arSensitive,
                               [&](std::string_view sMarker)
                               {
                                   return sLowered.find(sMarker) != std::string::npos;
                               });
}

class CEncoder
{
public:
    template <typename UInt> void UnsignedValue(UInt tValue)
    {
        static_assert(std::is_unsigned_v<UInt>);
        for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
        {
            bytes_.push_back(static_cast<std::byte>((tValue >> (nIndex * 8)) & 0xff));
        }
    }
    void Signed32(std::int32_t nValue)
    {
        UnsignedValue(std::bit_cast<std::uint32_t>(nValue));
    }
    void Boolean(bool bValue)
    {
        UnsignedValue<std::uint8_t>(bValue ? 1 : 0);
    }
    void string(std::string_view sValue)
    {
        UnsignedValue<std::uint32_t>(static_cast<std::uint32_t>(sValue.size()));
        bytes_.insert(bytes_.end(),
                      reinterpret_cast<const std::byte *>(sValue.data()),
                      reinterpret_cast<const std::byte *>(sValue.data() + sValue.size()));
    }
    std::vector<std::byte> Finish() &&
    {
        return std::move(bytes_);
    }

private:
    std::vector<std::byte> bytes_;
};

class CDecoder
{
public:
    explicit CDecoder(std::span<const std::byte> arBytes) : bytes_(arBytes)
    {
    }

    template <typename UInt> bool UnsignedValue(UInt &tValue)
    {
        static_assert(std::is_unsigned_v<UInt>);
        if (m_nCursor > bytes_.size() || bytes_.size() - m_nCursor < sizeof(UInt))
        {
            return false;
        }
        tValue = 0;
        for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
        {
            tValue |= static_cast<UInt>(std::to_integer<unsigned char>(bytes_[m_nCursor + nIndex])) << (nIndex * 8);
        }
        m_nCursor += sizeof(UInt);
        return true;
    }
    bool Signed32(std::int32_t &nValue)
    {
        std::uint32_t nBits = 0;
        if (!UnsignedValue(nBits))
        {
            return false;
        }
        nValue = std::bit_cast<std::int32_t>(nBits);
        return true;
    }
    bool Boolean(bool &bValue)
    {
        std::uint8_t nRaw = 0;
        if (!UnsignedValue(nRaw) || nRaw > 1)
        {
            return false;
        }
        bValue = nRaw != 0;
        return true;
    }
    bool string(std::string &sValue)
    {
        std::uint32_t nSize = 0;
        if (!UnsignedValue(nSize) || nSize > nKMaximumTextBytes || m_nCursor > bytes_.size() ||
            bytes_.size() - m_nCursor < nSize)
        {
            return false;
        }
        sValue.assign(reinterpret_cast<const char *>(bytes_.data() + m_nCursor), nSize);
        m_nCursor += nSize;
        return true;
    }
    [[nodiscard]] bool Finished() const noexcept
    {
        return m_nCursor == bytes_.size();
    }

private:
    std::span<const std::byte> bytes_;
    std::size_t m_nCursor{};
};

StorageStatus
PutAndFlush(StateStore &tStore, std::string_view sNameSpace, std::string sKey, std::span<const std::byte> arValue)
{
    auto tStatus = tStore.Set(std::string(sNameSpace), std::move(sKey), arValue);
    return tStatus ? tStore.Flush() : tStatus;
}

StorageStatus RemoveAndFlush(StateStore &tStore, std::string_view sNameSpace, const std::string &sKey)
{
    auto tStatus = tStore.Remove(std::string(sNameSpace), sKey);
    return tStatus ? tStore.Flush() : tStatus;
}

std::vector<std::byte> Encode(const ServerGroup &tGroup)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(1);
    tEncoder.string(tGroup.id);
    tEncoder.string(tGroup.name);
    tEncoder.Signed32(tGroup.sort_order);
    return std::move(tEncoder).Finish();
}

StorageResult<ServerGroup> DecodeGroup(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion = 0;
    ServerGroup tValue;
    if (arBytes.size() > nKMaximumRecordBytes || !tDecoder.UnsignedValue(nVersion) || nVersion != 1 ||
        !tDecoder.string(tValue.id) || !tDecoder.string(tValue.name) || !tDecoder.Signed32(tValue.sort_order) ||
        !tDecoder.Finished() || !IsValidId(tValue.id) || !IsValidText(tValue.name, false))
    {
        return StorageResult<ServerGroup>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid server group record"));
    }
    return StorageResult<ServerGroup>::Success(std::move(tValue));
}

std::vector<std::byte> Encode(const ServerProfile &tProfile)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(2);
    tEncoder.string(tProfile.id);
    tEncoder.Boolean(tProfile.group_id.has_value());
    if (tProfile.group_id)
    {
        tEncoder.string(*tProfile.group_id);
    }
    tEncoder.string(tProfile.name);
    tEncoder.string(tProfile.host);
    tEncoder.UnsignedValue(tProfile.port);
    tEncoder.string(tProfile.username);
    tEncoder.string(tProfile.initial_directory);
    tEncoder.UnsignedValue<std::uint8_t>(static_cast<std::uint8_t>(tProfile.authentication));
    tEncoder.Boolean(tProfile.credential_ref.has_value());
    if (tProfile.credential_ref)
    {
        tEncoder.string(*tProfile.credential_ref);
    }
    return std::move(tEncoder).Finish();
}

StorageResult<ServerProfile> DecodeProfile(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion = 0;
    std::uint8_t nAuthentication = 0;
    bool bHasGroup = false;
    bool bHasCredential = false;
    ServerProfile tValue;
    std::string sGroupId;
    std::string sCredentialRef;
    if (arBytes.size() > nKMaximumRecordBytes || !tDecoder.UnsignedValue(nVersion) ||
        (nVersion != 1 && nVersion != 2) || !tDecoder.string(tValue.id) || !tDecoder.Boolean(bHasGroup) ||
        (bHasGroup && !tDecoder.string(sGroupId)) || !tDecoder.string(tValue.name) || !tDecoder.string(tValue.host) ||
        !tDecoder.UnsignedValue(tValue.port) || !tDecoder.string(tValue.username) ||
        (nVersion >= 2 && !tDecoder.string(tValue.initial_directory)) || !tDecoder.UnsignedValue(nAuthentication) ||
        nAuthentication > static_cast<std::uint8_t>(AuthenticationKind::KeyboardInteractive) ||
        !tDecoder.Boolean(bHasCredential) || (bHasCredential && !tDecoder.string(sCredentialRef)) ||
        !tDecoder.Finished())
    {
        return StorageResult<ServerProfile>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid server profile record"));
    }
    if (bHasGroup)
    {
        tValue.group_id = std::move(sGroupId);
    }
    if (bHasCredential)
    {
        tValue.credential_ref = std::move(sCredentialRef);
    }
    tValue.authentication = static_cast<AuthenticationKind>(nAuthentication);
    if (!IsValidId(tValue.id) || (tValue.group_id && !IsValidId(*tValue.group_id)) ||
        !IsValidText(tValue.name, false) || !IsValidText(tValue.host, false) || !IsValidText(tValue.username) ||
        !IsValidText(tValue.initial_directory) || tValue.port == 0 ||
        (tValue.credential_ref && !IsValidText(*tValue.credential_ref, false)))
    {
        return StorageResult<ServerProfile>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid server profile fields"));
    }
    return StorageResult<ServerProfile>::Success(std::move(tValue));
}

std::vector<std::byte> Encode(const EditorRecoveryState &tState)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(1);
    tEncoder.string(tState.document_id);
    tEncoder.string(tState.remote_uri);
    tEncoder.string(tState.content_relative_path);
    tEncoder.string(tState.metadata_relative_path);
    tEncoder.Boolean(tState.dirty);
    return std::move(tEncoder).Finish();
}

StorageResult<EditorRecoveryState> DecodeEditorRecovery(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion = 0;
    EditorRecoveryState tValue;
    if (arBytes.size() > nKMaximumRecordBytes || !tDecoder.UnsignedValue(nVersion) || nVersion != 1 ||
        !tDecoder.string(tValue.document_id) || !tDecoder.string(tValue.remote_uri) ||
        !tDecoder.string(tValue.content_relative_path) || !tDecoder.string(tValue.metadata_relative_path) ||
        !tDecoder.Boolean(tValue.dirty) || !tDecoder.Finished() || !IsValidId(tValue.document_id) ||
        !IsValidText(tValue.remote_uri, false) || !IsSafeRelativeCachePath(tValue.content_relative_path) ||
        !IsSafeRelativeCachePath(tValue.metadata_relative_path))
    {
        return StorageResult<EditorRecoveryState>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid editor recovery record"));
    }
    return StorageResult<EditorRecoveryState>::Success(std::move(tValue));
}

std::vector<std::byte> Encode(const TransferRecoveryRecord &tRecord)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(2);
    tEncoder.UnsignedValue(tRecord.id);
    tEncoder.string(tRecord.source_uri);
    tEncoder.string(tRecord.target_uri);
    tEncoder.string(tRecord.effective_target_uri);
    tEncoder.UnsignedValue(tRecord.bytes_transferred);
    tEncoder.UnsignedValue(tRecord.bytes_total);
    tEncoder.UnsignedValue<std::uint8_t>(static_cast<std::uint8_t>(tRecord.state));
    tEncoder.UnsignedValue<std::uint8_t>(static_cast<std::uint8_t>(tRecord.conflict));
    tEncoder.Boolean(tRecord.move);
    tEncoder.Boolean(tRecord.verify_sha256);
    tEncoder.string(tRecord.error);
    return std::move(tEncoder).Finish();
}

StorageResult<TransferRecoveryRecord> DecodeTransferRecovery(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion = 0;
    std::uint8_t nState = 0;
    std::uint8_t nConflict = 0;
    TransferRecoveryRecord tValue;
    bool bDecoded = false;
    if (arBytes.size() <= nKMaximumRecordBytes && tDecoder.UnsignedValue(nVersion) &&
        (nVersion == 1 || nVersion == 2) && tDecoder.UnsignedValue(tValue.id) && tDecoder.string(tValue.source_uri) &&
        tDecoder.string(tValue.target_uri))
    {
        if (nVersion == 1)
        {
            tValue.effective_target_uri = tValue.target_uri;
            bDecoded = tDecoder.UnsignedValue(tValue.bytes_transferred) && tDecoder.UnsignedValue(tValue.bytes_total) &&
                       tDecoder.UnsignedValue(nState) && tDecoder.Boolean(tValue.verify_sha256) && tDecoder.Finished();
            // Version 1 did not persist the conflict policy. Resume is the only
            // safe interpretation for a potentially partial destination.
            tValue.conflict = TransferRecoveryConflictPolicy::Resume;
        }
        else
        {
            bDecoded = tDecoder.string(tValue.effective_target_uri) &&
                       tDecoder.UnsignedValue(tValue.bytes_transferred) && tDecoder.UnsignedValue(tValue.bytes_total) &&
                       tDecoder.UnsignedValue(nState) && tDecoder.UnsignedValue(nConflict) &&
                       tDecoder.Boolean(tValue.move) && tDecoder.Boolean(tValue.verify_sha256) &&
                       tDecoder.string(tValue.error) && tDecoder.Finished();
            if (bDecoded)
            {
                tValue.conflict = static_cast<TransferRecoveryConflictPolicy>(nConflict);
            }
        }
    }
    if (!bDecoded || tValue.id == 0 || nState > static_cast<std::uint8_t>(TransferRecoveryState::Failed) ||
        nConflict > static_cast<std::uint8_t>(TransferRecoveryConflictPolicy::Resume) ||
        !IsValidText(tValue.source_uri, false) || !IsValidText(tValue.target_uri, false) ||
        !IsValidText(tValue.effective_target_uri, false) || !IsValidText(tValue.error, true) ||
        tValue.bytes_transferred > tValue.bytes_total)
    {
        return StorageResult<TransferRecoveryRecord>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid transfer recovery record"));
    }
    tValue.state = static_cast<TransferRecoveryState>(nState);
    return StorageResult<TransferRecoveryRecord>::Success(std::move(tValue));
}

std::vector<std::byte> Encode(const PortForwardRecord &tRecord)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(1);
    tEncoder.UnsignedValue(tRecord.local_port);
    tEncoder.string(tRecord.bind_address);
    tEncoder.string(tRecord.target_address);
    tEncoder.UnsignedValue(tRecord.target_port);
    tEncoder.Boolean(tRecord.proxy_enabled);
    tEncoder.Boolean(tRecord.firewall_enabled);
    return std::move(tEncoder).Finish();
}

bool ValidPortForward(const PortForwardRecord &tRecord)
{
    return tRecord.local_port != 0 && tRecord.target_port != 0 &&
           (tRecord.bind_address == "127.0.0.1" || tRecord.bind_address == "0.0.0.0") &&
           IsValidText(tRecord.target_address, false);
}

std::string PortForwardKey(std::string_view sBindAddress, std::uint16_t nLocalPort)
{
    return std::string(sBindAddress) + "." + std::to_string(nLocalPort);
}

StorageResult<PortForwardRecord> DecodePortForward(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion{};
    PortForwardRecord tValue;
    if (arBytes.size() > nKMaximumRecordBytes || !tDecoder.UnsignedValue(nVersion) || nVersion != 1 ||
        !tDecoder.UnsignedValue(tValue.local_port) || !tDecoder.string(tValue.bind_address) ||
        !tDecoder.string(tValue.target_address) || !tDecoder.UnsignedValue(tValue.target_port) ||
        !tDecoder.Boolean(tValue.proxy_enabled) || !tDecoder.Boolean(tValue.firewall_enabled) || !tDecoder.Finished() ||
        !ValidPortForward(tValue))
    {
        return StorageResult<PortForwardRecord>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid port forward record"));
    }
    return StorageResult<PortForwardRecord>::Success(std::move(tValue));
}

std::string FirewallRuleKey(std::string_view sSessionId, std::uint16_t nLocalPort)
{
    return std::string(sSessionId) + "." + std::to_string(nLocalPort);
}

bool ValidFirewallRule(const FirewallRuleRecord &tRecord)
{
    return IsValidId(tRecord.session_id) && tRecord.session_id.size() == 32 && tRecord.local_port != 0 &&
           IsValidText(tRecord.display_name, false);
}

std::vector<std::byte> Encode(const FirewallRuleRecord &tRecord)
{
    CEncoder tEncoder;
    tEncoder.UnsignedValue<std::uint32_t>(1);
    tEncoder.string(tRecord.session_id);
    tEncoder.UnsignedValue(tRecord.local_port);
    tEncoder.string(tRecord.display_name);
    return std::move(tEncoder).Finish();
}

StorageResult<FirewallRuleRecord> DecodeFirewallRule(std::span<const std::byte> arBytes)
{
    CDecoder tDecoder(arBytes);
    std::uint32_t nVersion{};
    FirewallRuleRecord tValue;
    if (arBytes.size() > nKMaximumRecordBytes || !tDecoder.UnsignedValue(nVersion) || nVersion != 1 ||
        !tDecoder.string(tValue.session_id) || !tDecoder.UnsignedValue(tValue.local_port) ||
        !tDecoder.string(tValue.display_name) || !tDecoder.Finished() || !ValidFirewallRule(tValue))
    {
        return StorageResult<FirewallRuleRecord>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid firewall rule record"));
    }
    return StorageResult<FirewallRuleRecord>::Success(std::move(tValue));
}

template <typename Value, typename DecoderFunction>
StorageResult<std::optional<Value>>
FindRecord(const StateStore &tStore, std::string_view sNameSpace, const std::string &sKey, DecoderFunction tDecode)
{
    auto tBytes = tStore.Get(std::string(sNameSpace), sKey);
    if (!tBytes && tBytes.status().code == StorageErrc::not_found)
    {
        return StorageResult<std::optional<Value>>::Success(std::nullopt);
    }
    if (!tBytes)
    {
        return StorageResult<std::optional<Value>>::Failure(tBytes.status());
    }
    auto tValue = tDecode(tBytes.value());
    if (!tValue)
    {
        return StorageResult<std::optional<Value>>::Failure(tValue.status());
    }
    return StorageResult<std::optional<Value>>::Success(std::optional<Value>(std::move(tValue).value()));
}

template <typename Value, typename DecoderFunction>
StorageResult<std::vector<Value>>
ListRecords(const StateStore &tStore, std::string_view sNameSpace, DecoderFunction tDecode)
{
    auto tEntries = tStore.List(std::string(sNameSpace));
    if (!tEntries)
    {
        return StorageResult<std::vector<Value>>::Failure(tEntries.status());
    }
    std::vector<Value> arValues;
    arValues.reserve(tEntries.value().size());
    for (const auto &tEntry : tEntries.value())
    {
        auto tValue = tDecode(tEntry.value);
        if (!tValue)
        {
            return StorageResult<std::vector<Value>>::Failure(tValue.status());
        }
        arValues.push_back(std::move(tValue).value());
    }
    return StorageResult<std::vector<Value>>::Success(std::move(arValues));
}

} // namespace

StorageResult<std::unique_ptr<ApplicationRepository>> ApplicationRepository::Open(StateStore &tStore)
{
    // 首次打开直接写入当前 schema 版本；已有库必须完整解码且版本完全一致。
    // 不执行隐式迁移或自动删库；版本不匹配时明确失败，数据处置由用户决定。
    auto tSchema = tStore.Get(std::string(sKSchemaNamespace), std::string(sKSchemaVersionKey));
    if (!tSchema && tSchema.status().code == StorageErrc::not_found)
    {
        CEncoder tEncoder;
        tEncoder.UnsignedValue<std::uint32_t>(kCurrentSchemaVersion);
        auto tBytes = std::move(tEncoder).Finish();
        auto tStatus = PutAndFlush(tStore, sKSchemaNamespace, std::string(sKSchemaVersionKey), tBytes);
        if (!tStatus)
        {
            return StorageResult<std::unique_ptr<ApplicationRepository>>::Failure(std::move(tStatus));
        }
    }
    else if (!tSchema)
    {
        return StorageResult<std::unique_ptr<ApplicationRepository>>::Failure(tSchema.status());
    }
    else
    {
        CDecoder tDecoder(tSchema.value());
        std::uint32_t nVersion = 0;
        if (!tDecoder.UnsignedValue(nVersion) || !tDecoder.Finished())
        {
            return StorageResult<std::unique_ptr<ApplicationRepository>>::Failure(
                StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid schema version"));
        }
        if (nVersion != kCurrentSchemaVersion)
        {
            return StorageResult<std::unique_ptr<ApplicationRepository>>::Failure(
                StorageStatus::Error(StorageErrc::unsupported, L"Unsupported application state schema"));
        }
    }
    return StorageResult<std::unique_ptr<ApplicationRepository>>::Success(
        std::unique_ptr<ApplicationRepository>(new ApplicationRepository(tStore)));
}

StorageStatus ApplicationRepository::UpsertServerGroup(const ServerGroup &tGroup)
{
    if (!IsValidId(tGroup.id) || !IsValidText(tGroup.name, false))
    {
        return Invalid(L"Invalid server group");
    }
    const auto tBytes = Encode(tGroup);
    return PutAndFlush(m_tStore, sKServerGroupsNamespace, tGroup.id, tBytes);
}

StorageResult<std::optional<ServerGroup>> ApplicationRepository::FindServerGroup(const std::string &sId) const
{
    if (!IsValidId(sId))
    {
        return StorageResult<std::optional<ServerGroup>>::Failure(Invalid(L"Invalid group id"));
    }
    return FindRecord<ServerGroup>(m_tStore, sKServerGroupsNamespace, sId, DecodeGroup);
}

StorageResult<std::vector<ServerGroup>> ApplicationRepository::ListServerGroups() const
{
    return ListRecords<ServerGroup>(m_tStore, sKServerGroupsNamespace, DecodeGroup);
}

StorageStatus ApplicationRepository::RemoveServerGroup(const std::string &sId)
{
    return RemoveServerGroupAndUngroup(sId);
}

StorageStatus ApplicationRepository::RemoveServerGroupAndUngroup(const std::string &sId)
{
    auto tGroup = FindServerGroup(sId);
    if (!tGroup)
    {
        return tGroup.status();
    }
    if (!tGroup.value())
    {
        return StorageStatus::Error(StorageErrc::not_found, L"Server group does not exist");
    }
    auto tProfiles = ListServerProfiles();
    if (!tProfiles)
    {
        return tProfiles.status();
    }
    // 先构造全部变更，再交给底层事务；序列化失败不得留下半数成员已移组的状态。
    std::vector<StateMutation> arChanges;
    arChanges.reserve(tProfiles.value().size() + 1);
    for (auto &tProfile : tProfiles.value())
    {
        if (tProfile.group_id != sId)
        {
            continue;
        }
        tProfile.group_id.reset();
        arChanges.push_back(
            {StateMutation::Kind::Set, std::string(sKServerProfilesNamespace), tProfile.id, Encode(tProfile)});
    }
    arChanges.push_back({StateMutation::Kind::Remove, std::string(sKServerGroupsNamespace), sId, {}});
    return m_tStore.ApplyBatch(arChanges);
}

StorageStatus ApplicationRepository::UpsertServerProfile(const ServerProfile &tProfile)
{
    if (!IsValidId(tProfile.id) || (tProfile.group_id && !IsValidId(*tProfile.group_id)) ||
        !IsValidText(tProfile.name, false) || !IsValidText(tProfile.host, false) || !IsValidText(tProfile.username) ||
        !IsValidText(tProfile.initial_directory) || tProfile.port == 0 ||
        (tProfile.credential_ref && !IsValidText(*tProfile.credential_ref, false)))
    {
        return Invalid(L"Invalid server profile");
    }
    const auto tBytes = Encode(tProfile);
    return PutAndFlush(m_tStore, sKServerProfilesNamespace, tProfile.id, tBytes);
}

StorageResult<std::optional<ServerProfile>> ApplicationRepository::FindServerProfile(const std::string &sId) const
{
    if (!IsValidId(sId))
    {
        return StorageResult<std::optional<ServerProfile>>::Failure(Invalid(L"Invalid server profile id"));
    }
    return FindRecord<ServerProfile>(m_tStore, sKServerProfilesNamespace, sId, DecodeProfile);
}

StorageResult<std::vector<ServerProfile>> ApplicationRepository::ListServerProfiles() const
{
    return ListRecords<ServerProfile>(m_tStore, sKServerProfilesNamespace, DecodeProfile);
}

StorageStatus ApplicationRepository::RemoveServerProfile(const std::string &sId)
{
    if (!IsValidId(sId))
    {
        return Invalid(L"Invalid server profile id");
    }
    return RemoveAndFlush(m_tStore, sKServerProfilesNamespace, sId);
}

StorageStatus ApplicationRepository::SetSetting(std::string sKey, std::string sValue)
{
    if (!IsValidId(sKey) || !IsValidText(sValue) || LooksSensitiveSettingKey(sKey))
    {
        return Invalid(L"Invalid or sensitive setting key/value");
    }
    const auto tBytes = std::span<const std::byte>(reinterpret_cast<const std::byte *>(sValue.data()), sValue.size());
    return PutAndFlush(m_tStore, sKSettingsNamespace, std::move(sKey), tBytes);
}

StorageResult<std::optional<std::string>> ApplicationRepository::GetSetting(const std::string &sKey) const
{
    if (!IsValidId(sKey) || LooksSensitiveSettingKey(sKey))
    {
        return StorageResult<std::optional<std::string>>::Failure(Invalid(L"Invalid or sensitive setting key"));
    }
    auto tBytes = m_tStore.Get(std::string(sKSettingsNamespace), sKey);
    if (!tBytes && tBytes.status().code == StorageErrc::not_found)
    {
        return StorageResult<std::optional<std::string>>::Success(std::nullopt);
    }
    if (!tBytes)
    {
        return StorageResult<std::optional<std::string>>::Failure(tBytes.status());
    }
    if (tBytes.value().empty())
    {
        return StorageResult<std::optional<std::string>>::Success(std::string{});
    }
    return StorageResult<std::optional<std::string>>::Success(
        std::string(reinterpret_cast<const char *>(tBytes.value().data()), tBytes.value().size()));
}

StorageStatus ApplicationRepository::RemoveSetting(const std::string &sKey)
{
    if (!IsValidId(sKey) || LooksSensitiveSettingKey(sKey))
    {
        return Invalid(L"Invalid or sensitive setting key");
    }
    return RemoveAndFlush(m_tStore, sKSettingsNamespace, sKey);
}

StorageStatus ApplicationRepository::UpsertEditorRecovery(const EditorRecoveryState &tState)
{
    if (!IsValidId(tState.document_id) || !IsValidText(tState.remote_uri, false) ||
        !IsSafeRelativeCachePath(tState.content_relative_path) ||
        !IsSafeRelativeCachePath(tState.metadata_relative_path))
    {
        return Invalid(L"Invalid editor recovery state");
    }
    const auto tBytes = Encode(tState);
    return PutAndFlush(m_tStore, sKEditorRecoveryNamespace, tState.document_id, tBytes);
}

StorageResult<std::vector<EditorRecoveryState>> ApplicationRepository::ListEditorRecovery() const
{
    return ListRecords<EditorRecoveryState>(m_tStore, sKEditorRecoveryNamespace, DecodeEditorRecovery);
}

StorageStatus ApplicationRepository::RemoveEditorRecovery(const std::string &sDocumentId)
{
    if (!IsValidId(sDocumentId))
    {
        return Invalid(L"Invalid document id");
    }
    return RemoveAndFlush(m_tStore, sKEditorRecoveryNamespace, sDocumentId);
}

StorageStatus ApplicationRepository::UpsertTransferRecovery(const TransferRecoveryRecord &tRecord)
{
    if (tRecord.id == 0 || !IsValidText(tRecord.source_uri, false) || !IsValidText(tRecord.target_uri, false) ||
        !IsValidText(tRecord.effective_target_uri, false) || !IsValidText(tRecord.error, true) ||
        tRecord.conflict > TransferRecoveryConflictPolicy::Resume || tRecord.bytes_transferred > tRecord.bytes_total)
    {
        return Invalid(L"Invalid transfer recovery record");
    }
    const auto tBytes = Encode(tRecord);
    return PutAndFlush(m_tStore, sKTransferRecoveryNamespace, std::to_string(tRecord.id), tBytes);
}

StorageResult<std::vector<TransferRecoveryRecord>> ApplicationRepository::ListTransferRecovery() const
{
    return ListRecords<TransferRecoveryRecord>(m_tStore, sKTransferRecoveryNamespace, DecodeTransferRecovery);
}

StorageStatus ApplicationRepository::RemoveTransferRecovery(std::uint64_t nId)
{
    if (nId == 0)
    {
        return Invalid(L"Invalid transfer id");
    }
    return RemoveAndFlush(m_tStore, sKTransferRecoveryNamespace, std::to_string(nId));
}

StorageStatus ApplicationRepository::UpsertPortForward(const PortForwardRecord &tRecord)
{
    if (!ValidPortForward(tRecord))
    {
        return Invalid(L"Invalid port forward");
    }
    const auto tBytes = Encode(tRecord);
    return PutAndFlush(
        m_tStore, sKPortForwardsNamespace, PortForwardKey(tRecord.bind_address, tRecord.local_port), tBytes);
}

StorageResult<std::vector<PortForwardRecord>> ApplicationRepository::ListPortForwards() const
{
    return ListRecords<PortForwardRecord>(m_tStore, sKPortForwardsNamespace, DecodePortForward);
}

StorageStatus ApplicationRepository::RemovePortForward(const std::string &sBindAddress, std::uint16_t nLocalPort)
{
    if ((sBindAddress != "127.0.0.1" && sBindAddress != "0.0.0.0") || nLocalPort == 0)
    {
        return Invalid(L"Invalid port forward identity");
    }
    return RemoveAndFlush(m_tStore, sKPortForwardsNamespace, PortForwardKey(sBindAddress, nLocalPort));
}

StorageStatus ApplicationRepository::UpsertFirewallRule(const FirewallRuleRecord &tRecord)
{
    if (!ValidFirewallRule(tRecord))
    {
        return Invalid(L"Invalid firewall rule");
    }
    const auto tBytes = Encode(tRecord);
    return PutAndFlush(
        m_tStore, sKFirewallRulesNamespace, FirewallRuleKey(tRecord.session_id, tRecord.local_port), tBytes);
}

StorageResult<std::vector<FirewallRuleRecord>> ApplicationRepository::ListFirewallRules() const
{
    return ListRecords<FirewallRuleRecord>(m_tStore, sKFirewallRulesNamespace, DecodeFirewallRule);
}

StorageStatus ApplicationRepository::RemoveFirewallRule(const std::string &sSessionId, std::uint16_t nLocalPort)
{
    if (!IsValidId(sSessionId) || sSessionId.size() != 32 || nLocalPort == 0)
    {
        return Invalid(L"Invalid firewall rule identity");
    }
    return RemoveAndFlush(m_tStore, sKFirewallRulesNamespace, FirewallRuleKey(sSessionId, nLocalPort));
}

StorageStatus ApplicationRepository::Flush()
{
    return m_tStore.Flush();
}

} // namespace SLink::storage
