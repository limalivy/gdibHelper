#pragma once

#include "helper.h"

#include <windows.h>

namespace helper {
class Handle {
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { Reset(); }
    HANDLE get() const { return value_; }
    bool valid() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }
    void Reset(HANDLE value = INVALID_HANDLE_VALUE) {
        if (valid()) {
            CloseHandle(value_);
        }
        value_ = value;
    }

private:
    HANDLE value_;
};

std::wstring WithWinError(std::wstring message, DWORD code);
bool ExistingFile(const fs::path& path);
bool ExistingDirectory(const fs::path& path);
std::wstring UniqueSuffix();
fs::path GdibDirectory(const fs::path& local_app_data);

class OperationLock {
public:
    OperationLock();
    ~OperationLock();

private:
    Handle mutex_;
};

void RequireGameClosed();

class StagedFile {
public:
    explicit StagedFile(const fs::path& directory);
    StagedFile(const StagedFile&) = delete;
    StagedFile& operator=(const StagedFile&) = delete;
    ~StagedFile();

    void Append(const Bytes& bytes);
    void Write(const Bytes& bytes);
    bool MoveTo(const fs::path& destination, bool replace = true);
    const fs::path& Preserve();

private:
    void Flush();
    fs::path path_;
    Handle file_;
    bool owned_ = false;
};
}
