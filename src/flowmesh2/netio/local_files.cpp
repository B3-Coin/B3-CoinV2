// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#include <flowmesh2/netio/local_files.h>

#include <flowmesh2/storage/journal_commit.h>
#include <random.h>

#include <fcntl.h>
#ifdef WIN32
#include <windows.h>
#include <aclapi.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <system_error>
#include <vector>

namespace flowmesh2::netio {
namespace {

constexpr Error OPEN_FAILED{ErrorCode::STORAGE_FATAL, "cannot open private key file"};
constexpr Error UNSAFE_MODE{ErrorCode::INVALID_INPUT, "private key file has unsafe permissions or ownership"};

#ifdef WIN32
std::vector<unsigned char> CurrentUser()
{
    HANDLE token{nullptr};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return std::vector<unsigned char>{};
    DWORD bytes{0};
    (void)GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<unsigned char> user(bytes);
    const bool read{bytes != 0 && GetTokenInformation(token, TokenUser, user.data(), bytes, &bytes)};
    CloseHandle(token);
    if (!read) user.clear();
    return user;
}

PSID UserSid(const std::vector<unsigned char>& user)
{
    return reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
}

HANDLE CreatePrivateHandle(const fs::path& path)
{
    const auto user{CurrentUser()};
    if (user.empty()) return INVALID_HANDLE_VALUE;
    const PSID sid{UserSid(user)};
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = FILE_ALL_ACCESS;
    entry.grfAccessMode = SET_ACCESS;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    PACL acl{nullptr};
    if (SetEntriesInAclW(1, &entry, nullptr, &acl) != ERROR_SUCCESS) return INVALID_HANDLE_VALUE;
    SECURITY_DESCRIPTOR descriptor{};
    HANDLE file{INVALID_HANDLE_VALUE};
    if (InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
        SetSecurityDescriptorOwner(&descriptor, sid, FALSE) &&
        SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) &&
        SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
        file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    LocalFree(acl);
    return file;
}

bool PrivateHandle(HANDLE file)
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || info.nNumberOfLinks != 1) return false;

    const auto user{CurrentUser()};
    if (user.empty()) return false;
    PSID owner{nullptr};
    PACL acl{nullptr};
    PSECURITY_DESCRIPTOR descriptor{nullptr};
    if (GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    const PSID user_sid{UserSid(user)};
    bool safe{owner && EqualSid(owner, user_sid) && acl && IsValidAcl(acl)};
    for (DWORD i{0}; safe && i < acl->AceCount; ++i) {
        void* raw{nullptr};
        if (!GetAce(acl, i, &raw)) {
            safe = false;
            break;
        }
        const auto* ace{static_cast<const ACCESS_ALLOWED_ACE*>(raw)};
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || ace->Header.AceSize < sizeof(ACCESS_ALLOWED_ACE)) {
            safe = false;
            break;
        }
        PSID sid{const_cast<DWORD*>(&ace->SidStart)};
        safe = IsValidSid(sid) && (EqualSid(sid, user_sid) || IsWellKnownSid(sid, WinLocalSystemSid) ||
                                  IsWellKnownSid(sid, WinBuiltinAdministratorsSid));
    }
    LocalFree(descriptor);
    return safe;
}

std::FILE* StreamOf(HANDLE file, int flags, const char* mode)
{
    const int fd{_open_osfhandle(reinterpret_cast<intptr_t>(file), flags | _O_BINARY | _O_NOINHERIT)};
    if (fd < 0) {
        CloseHandle(file);
        return nullptr;
    }
    std::FILE* stream{_fdopen(fd, mode)};
    if (!stream) _close(fd);
    return stream;
}
#endif

bool WritePublished(const fs::path& path, std::string_view bytes, LocalFileAccess access, bool replace)
{
    const fs::path directory{path.parent_path()};
    const fs::path temporary{directory / fs::u8path(".fm2-" + GetRandHash().GetHex() + ".tmp")};
    std::FILE* stream{CreateLocalFile(temporary, access)};
    if (!stream) return false;
    bool ok{std::fwrite(bytes.data(), 1, bytes.size(), stream) == bytes.size()};
    if (ok && !replace) {
#ifdef WIN32
        const int fd{_fileno(stream)};
#else
        const int fd{fileno(stream)};
#endif
        ok = std::fflush(stream) == 0 && storage::JournalCommit(fd).has_value();
    }
    ok = std::fclose(stream) == 0 && ok;
    std::error_code ec;
    if (ok) {
#ifdef WIN32
        const DWORD flags{replace ? MOVEFILE_REPLACE_EXISTING : MOVEFILE_WRITE_THROUGH};
        if (MoveFileExW(temporary.c_str(), path.c_str(), flags)) return true;
#else
        if (replace) {
            fs::rename(temporary, path, ec);
            if (!ec) return true;
        } else if (link(temporary.c_str(), path.c_str()) == 0) {
            fs::remove(temporary, ec);
            return storage::CommitDirectory(directory.empty() ? fs::u8path(".") : directory).has_value();
        }
#endif
    }
    fs::remove(temporary, ec);
    return false;
}

} // namespace

std::FILE* OpenLocalFile(const fs::path& path)
{
#ifdef WIN32
    return _wfopen(path.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

std::FILE* CreateLocalFile(const fs::path& path, LocalFileAccess access)
{
#ifdef WIN32
    if (access == LocalFileAccess::PRIVATE) {
        const HANDLE file{CreatePrivateHandle(path)};
        return file == INVALID_HANDLE_VALUE ? nullptr : StreamOf(file, _O_WRONLY, "wb");
    }
    const int fd{_wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE)};
    if (fd < 0) return nullptr;
    std::FILE* stream{_fdopen(fd, "wb")};
    if (!stream) _close(fd);
    return stream;
#else
    const int fd{open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, access == LocalFileAccess::PRIVATE ? 0600 : 0644)};
    if (fd < 0) return nullptr;
    std::FILE* stream{fdopen(fd, "wb")};
    if (!stream) close(fd);
    return stream;
#endif
}

Result<std::FILE*> OpenPrivateFile(const fs::path& path, bool tighten_posix_mode)
{
#ifdef WIN32
    (void)tighten_posix_mode;
    const HANDLE file{CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (file == INVALID_HANDLE_VALUE) return OPEN_FAILED;
    if (!PrivateHandle(file)) {
        CloseHandle(file);
        return UNSAFE_MODE;
    }
    std::FILE* stream{StreamOf(file, _O_RDONLY, "rb")};
#else
    const int fd{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
    if (fd < 0) return OPEN_FAILED;
    struct stat info{};
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() ||
        (tighten_posix_mode ? ((info.st_mode & 07777) != 0600 && fchmod(fd, 0600) != 0)
                            : (info.st_mode & (S_IRWXG | S_IRWXO)) != 0)) {
        close(fd);
        return UNSAFE_MODE;
    }
    std::FILE* stream{fdopen(fd, "rb")};
    if (!stream) close(fd);
#endif
    if (!stream) return OPEN_FAILED;
    return Ok(stream);
}

bool WriteNewLocalFile(const fs::path& path, std::string_view bytes, LocalFileAccess access)
{
    return WritePublished(path, bytes, access, /*replace=*/false);
}

bool ReplaceLocalFile(const fs::path& path, std::string_view bytes, LocalFileAccess access)
{
    return WritePublished(path, bytes, access, /*replace=*/true);
}

} // namespace flowmesh2::netio
