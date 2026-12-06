#pragma once
#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <memory>
#include <new>
#include <variant>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <filesystem>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace portal::pal_shell {
enum class InputCreateStage { allocation, file, descriptor, write };
struct InputCreateFailure {
    InputCreateStage stage;
    int error;
    std::string diagnostic() const {
        const char* prefix = stage == InputCreateStage::allocation ? "stdin owner allocation" :
            stage == InputCreateStage::file ? "stdin file" :
            stage == InputCreateStage::descriptor ? "stdin descriptor" : "stdin write";
        return std::string(prefix) + ": " + std::error_code(error, std::generic_category()).message();
    }
};
// A finite input, independent of pipe capacity. The child inherits its own
// descriptor; closing the parent's copy never truncates unread input.
class InputFile {
    FILE* file_ = nullptr;
    InputFile() = default;
public:
#ifndef _WIN32
    using CreateOutcome = std::variant<std::unique_ptr<InputFile>, InputCreateFailure>;
    static CreateOutcome create(const std::string& bytes) noexcept {
        std::unique_ptr<InputFile> owner(new(std::nothrow) InputFile);
        if(!owner) return InputCreateFailure{InputCreateStage::allocation, ENOMEM};
        owner->file_ = std::tmpfile();
        if(!owner->file_) return InputCreateFailure{InputCreateStage::file, errno};
        if(fcntl(owner->fd(), F_SETFD, FD_CLOEXEC) < 0)
            return InputCreateFailure{InputCreateStage::descriptor, errno};
        if(std::fwrite(bytes.data(), 1, bytes.size(), owner->file_) != bytes.size()
            || std::fflush(owner->file_) || std::fseek(owner->file_, 0, SEEK_SET))
            return InputCreateFailure{InputCreateStage::write, errno ? errno : EIO};
        return owner;
    }
#endif
#if defined(_WIN32) || defined(__cpp_exceptions)
    explicit InputFile(const std::string& bytes) {
#ifndef _WIN32
        auto result = create(bytes);
        if(auto failure = std::get_if<InputCreateFailure>(&result)) {
            const char* prefix = failure->stage == InputCreateStage::file ? "stdin file" :
                failure->stage == InputCreateStage::descriptor ? "stdin descriptor" : "stdin write";
            throw std::system_error(failure->error, std::generic_category(), prefix);
        }
        auto owner = std::get<std::unique_ptr<InputFile>>(std::move(result));
        file_ = owner->file_;
        owner->file_ = nullptr;
#else
        unsigned char random[16];
        if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
            throw std::runtime_error("stdin identity generation failed");
        std::string name = "pal-native-shell-input-";
        for (auto byte : random) {
            name += "0123456789abcdef"[byte >> 4];
            name += "0123456789abcdef"[byte & 15];
        }
        auto path = std::filesystem::temp_directory_path() / name;
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("stdin file creation failed");
        int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY | _O_NOINHERIT);
        if (descriptor < 0) { CloseHandle(handle); throw std::runtime_error("stdin descriptor failed"); }
        file_ = _fdopen(descriptor, "w+b");
        if (!file_) _close(descriptor);
        if (!file_) throw std::system_error(errno, std::generic_category(), "stdin file");
        try {
            if (_setmode(fd(), _O_BINARY) < 0)
                throw std::system_error(errno, std::generic_category(), "stdin descriptor");
            if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()
                || std::fflush(file_) || std::fseek(file_, 0, SEEK_SET))
                throw std::system_error(errno ? errno : EIO, std::generic_category(), "stdin write");
        } catch (...) { std::fclose(file_); throw; }
#endif
    }
#endif
    ~InputFile() { if(file_) std::fclose(file_); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;
    int fd() const {
#ifdef _WIN32
        return _fileno(file_);
#else
        return fileno(file_);
#endif
    }
};
}
