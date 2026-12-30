#include "private_files.h"

#include <openssl/rand.h>
#include <array>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rm::recorder {
namespace fs = std::filesystem;
namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("private file access failed (check permissions, path and free space)");
}

#ifdef _WIN32
using Handle = HANDLE;
const auto invalid = INVALID_HANDLE_VALUE;
void closeHandle(Handle h) { CloseHandle(h); }

struct User {
    std::vector<BYTE> token;
    PSID sid;
    User() {
        HANDLE t{};
        require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t));
        DWORD n = 0;
        GetTokenInformation(t, TokenUser, nullptr, 0, &n);
        token.resize(n);
        bool ok = GetTokenInformation(t, TokenUser, token.data(), n, &n);
        CloseHandle(t);
        require(ok);
        sid = reinterpret_cast<TOKEN_USER*>(token.data())->User.Sid;
    }
};

struct PrivateAccess {
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    PrivateAccess() {
        User user;
        LPWSTR value{};
        require(ConvertSidToStringSidW(user.sid, &value));
        const auto policy = std::wstring(L"O:") + value + L"D:P(A;OICI;FA;;;" + value + L")";
        LocalFree(value);
        require(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            policy.c_str(), SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr));
    }
    ~PrivateAccess() { LocalFree(sa.lpSecurityDescriptor); }
};

Handle openFile(const Path& path, bool create, bool directory = false) {
    if (create) {
        PrivateAccess access;
        return CreateFileW(path.c_str(), GENERIC_WRITE | READ_CONTROL, 0, &access.sa, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    }
    return CreateFileW(path.c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT |
                       (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
}

bool valid(Handle h, bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (!directory && info.nNumberOfLinks != 1)) return false;
    User user;
    PSID owner{};
    PACL acl{};
    PSECURITY_DESCRIPTOR sd{};
    if (GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, nullptr, &acl, nullptr, &sd) != ERROR_SUCCESS) return false;
    bool ok = owner && EqualSid(owner, user.sid) && acl && acl->AceCount > 0;
    for (DWORD i = 0; ok && i < acl->AceCount; ++i) {
        void* ptr{};
        ok = GetAce(acl, i, &ptr);
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(ptr);
        ok = ok && ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
             EqualSid(&ace->SidStart, user.sid);
    }
    LocalFree(sd);
    return ok;
}
#else
using Handle = int;
constexpr Handle invalid = -1;
void closeHandle(Handle h) { ::close(h); }

Handle openFile(const Path& path, bool create, bool directory = false) {
    const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
        (create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY) | (directory ? O_DIRECTORY : 0);
    return ::open(path.c_str(), flags, 0600);
}
bool valid(Handle h, bool directory) {
    struct stat st{};
    return ::fstat(h, &st) == 0 && st.st_uid == ::geteuid() && (st.st_mode & 0077) == 0 &&
           (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1);
}
#endif

struct File {
    Handle h = invalid;
    explicit File(Handle value) : h(value) { require(h != invalid); }
    ~File() { close(); }
    File(const File&) = delete;
    void close() { if (h != invalid) closeHandle(std::exchange(h, invalid)); }
    void flush() {
#ifdef _WIN32
        require(FlushFileBuffers(h));
#else
        require(::fsync(h) == 0);
#endif
    }
    void write(const void* data, size_t n) {
        auto* p = static_cast<const uint8_t*>(data);
        while (n) {
#ifdef _WIN32
            DWORD done{};
            require(WriteFile(h, p, static_cast<DWORD>(n), &done, nullptr) && done);
#else
            const auto done = ::write(h, p, n);
            if (done < 0 && errno == EINTR) continue;
            require(done > 0);
#endif
            p += done;
            n -= done;
        }
    }
    uint64_t size() const {
#ifdef _WIN32
        LARGE_INTEGER size{};
        require(GetFileSizeEx(h, &size) && size.QuadPart >= 0);
        return static_cast<uint64_t>(size.QuadPart);
#else
        struct stat st{};
        require(::fstat(h, &st) == 0 && st.st_size >= 0);
        return static_cast<uint64_t>(st.st_size);
#endif
    }
    void read(std::span<uint8_t> bytes) {
#ifdef _WIN32
        DWORD count{};
        require(bytes.size() <= MAXDWORD &&
                ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) &&
                count == bytes.size());
#else
        while (!bytes.empty()) {
            const auto n = ::read(h, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            require(n > 0);
            bytes = bytes.subspan(n);
        }
#endif
    }
};

void syncDirectory(const Path& directory) {
#ifndef _WIN32
    File f(openFile(directory.empty() ? Path(".") : directory, false, true));
    f.flush();
#else
    (void)directory;
#endif
}

std::string suffix() {
    uint64_t n{};
    require(RAND_bytes(reinterpret_cast<uint8_t*>(&n), sizeof(n)));
    return std::to_string(n);
}
} // namespace

void createVault(const Path& path) {
    checkedDestination(path);
#ifdef _WIN32
    PrivateAccess access;
    require(CreateDirectoryW(path.c_str(), &access.sa));
#else
    require(::mkdir(path.c_str(), 0700) == 0);
#endif
    checkVault(path);
    syncDirectory(path.parent_path());
}

void checkVault(const Path& path) {
    checkedDestination(path);
    File f(openFile(path, false, true));
    require(valid(f.h, true));
}

void checkFile(const Path& path) {
#ifdef _WIN32
    File f(openFile(path, false));
    require(valid(f.h, false));
#else
    // Closing an unrelated descriptor for a live SQLite file can release
    // all POSIX record locks held by this process on that inode.
    struct stat st{};
    require(::lstat(path.c_str(), &st) == 0 && st.st_uid == ::geteuid() &&
            (st.st_mode & 0077) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1);
#endif
}

#ifdef _WIN32
void prepareWalFiles(const Path& directory) {
    // SQLite uses the token's default owner for new files. In an elevated
    // session that can be the Administrators group instead of the user.
    // A reader may also need to create these files. Never replace or change
    // the permissions of an existing sidecar, including after a crash.
    PrivateAccess access;
    for (auto name : {L"archive.db-wal", L"archive.db-shm"}) {
        const auto path = directory / name;
        const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &access.sa, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == invalid) {
            const auto error = GetLastError();
            require(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS);
            checkFile(path);
        } else {
            File created(handle);
            require(valid(created.h, false));
        }
    }
}
#endif

void readFile(const Path& path, std::span<uint8_t> bytes) {
    File f(openFile(path, false));
    require(valid(f.h, false) && f.size() == bytes.size());
    f.read(bytes);
}

struct Input::State {
    File file;
    uint64_t consumed{};
    explicit State(const Path& path) : file(openFile(path,false)) {
        require(valid(file.h,false));
    }
};
Input::Input(const Path& path) : state_(std::make_unique<State>(path)) {}
Input::~Input() = default;
void Input::read(std::span<uint8_t> bytes) {
    state_->file.read(bytes);
    state_->consumed += bytes.size();
}
void Input::requireEnd() const {
    require(state_->consumed == state_->file.size() && valid(state_->file.h,false));
}

void saveFile(const Path& path, std::span<const uint8_t> bytes) {
    File f(openFile(path, true));
    require(valid(f.h,false));
    f.write(bytes.data(), bytes.size());
    f.flush();
    f.close();
    syncDirectory(path.parent_path());
}

// Resolve no links in a destination path. Keep the original parent bound
// while writing and publishing the stage, even if the pathname is renamed.
Path checkedDestination(const Path& p) {
    const auto absolute = fs::absolute(p);
    require(absolute.has_filename() && absolute.filename()!="." && absolute.filename()!="..");
    for (Path d = absolute.parent_path(); d!=d.root_path(); d = d.parent_path()) {
#ifdef _WIN32
        auto flags = GetFileAttributesW(d.c_str());
        require(flags!=INVALID_FILE_ATTRIBUTES && !(flags & FILE_ATTRIBUTE_REPARSE_POINT));
#else
        require(fs::symlink_status(d).type() == fs::file_type::directory);
#endif
    }
    return absolute.lexically_normal();
}

struct Output::State {
    Path target, stage;
    File directory;
    File file;
    explicit State(const Path& p)
        : target(p), stage(p.parent_path() / (".rm-export-" + suffix())),
#ifdef _WIN32
        directory(CreateFileW(p.parent_path().c_str(), FILE_READ_ATTRIBUTES,
                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)),
        file(openFile(stage,true))
#else
        directory(openFile(p.parent_path(),false,true)),
        file(::openat(directory.h,stage.filename().c_str(),
                      O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_EXCL | O_WRONLY,0600))
#endif
    {}
    ~State() {
        file.close();
#ifdef _WIN32
        std::error_code ec;
        if (!stage.empty()) fs::remove(stage, ec);
#else
        if (!stage.empty()) ::unlinkat(directory.h,stage.filename().c_str(),0);
#endif
    }
};
Output::Output(const Path& p) : state_(std::make_unique<State>(p)) {
    require(valid(state_->file.h,false));
}
Output::~Output() = default;
void Output::write(std::string_view bytes) { state_->file.write(bytes.data(), bytes.size()); }
void Output::publish() {
    auto& s = *state_;
    s.file.flush();
    require(valid(s.file.h,false));
#ifdef _WIN32
    s.file.close();
    require(MoveFileExW(s.stage.c_str(), s.target.c_str(), MOVEFILE_WRITE_THROUGH));
#else
    struct stat original{}, named{};
    auto name = s.stage.filename();
    require(::fstat(s.file.h,&original)==0 &&
            ::fstatat(s.directory.h,name.c_str(),&named,AT_SYMLINK_NOFOLLOW)==0 &&
            original.st_ino==named.st_ino && original.st_dev==named.st_dev);
    require(::linkat(s.directory.h,name.c_str(),s.directory.h,s.target.filename().c_str(),0)==0);
    require(::unlinkat(s.directory.h,name.c_str(),0)==0);
    s.directory.flush();
#endif
    s.stage.clear();
}

// The lock is released by the OS even on abrupt termination. A stop marker
// from a previous generation is discarded only by the new lock owner.
struct WriterLock::State {
    Path marker;
    File lock;
#ifdef _WIN32
    // Hold the directory without FILE_SHARE_DELETE for this writer's lifetime.
    File directory;
#endif
    static Handle acquire(const Path& p) {
#ifdef _WIN32
        return CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
#else
        return openFile(p, false);
#endif
    }
    explicit State(const Path& root)
        : marker(root / "stop.request"), lock(acquire(root / "writer.lock"))
#ifdef _WIN32
        , directory(CreateFileW(root.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr))
#endif
    {
        require(valid(lock.h, false));
#ifdef _WIN32
        OVERLAPPED position{};
        bool acquired = LockFileEx(lock.h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                                   0, 1, 0, &position);
#else
        bool acquired = ::flock(lock.h, LOCK_EX | LOCK_NB) == 0;
#endif
        if (!acquired) throw std::runtime_error("another recorder is active");
        fs::remove(marker);
    }
};
WriterLock::WriterLock(const Path& p) : state_(std::make_unique<State>(p)) {}
WriterLock::~WriterLock() = default;
bool WriterLock::shouldStop() const { return fs::exists(state_->marker); }
void WriterLock::requestStop(const Path& p) {
    checkVault(p);
    checkFile(p / "writer.lock");
    if (!fs::exists(p / "stop.request")) saveFile(p / "stop.request", {});
}

} // namespace rm::recorder
