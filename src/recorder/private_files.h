#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

namespace rm::recorder {
using Path = std::filesystem::path;

// All vault files are regular owner-private files. Never reuse an existing
// destination on enrollment or export.
void createVault(const Path&);
void checkVault(const Path&);
void checkFile(const Path&);
#ifdef _WIN32
void prepareWalFiles(const Path& directory);
#endif
void readFile(const Path&, std::span<uint8_t>);
void saveFile(const Path&, std::span<const uint8_t>);
Path checkedDestination(const Path&);

// Read a private regular file on a single checked handle. The caller checks
// that the last expected record ends exactly at EOF.
class Input {
public:
    explicit Input(const Path& path);
    ~Input();
    void read(std::span<uint8_t>);
    void requireEnd() const;
private:
    struct State;
    std::unique_ptr<State> state_;
};

// Owner-only stage in the target directory. Publish with no-replace semantics.
class Output {
public:
    explicit Output(const Path& target);
    ~Output();
    void write(std::string_view);
    void publish();
private:
    struct State;
    std::unique_ptr<State> state_;
};

class WriterLock {
public:
    explicit WriterLock(const Path& directory);
    ~WriterLock();
    bool shouldStop() const;
    static void requestStop(const Path& directory);
private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace rm::recorder
