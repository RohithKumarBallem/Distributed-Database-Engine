#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ddb {

uint32_t crc32(const std::string& data);

// Append-only log of records framed as [length][crc32][payload]. Replay stops at the
// first torn or corrupt record and truncates it, so a crash mid-write is recoverable.
class Wal {
public:
    explicit Wal(std::string path);
    std::vector<std::string> replay();
    void append(const std::string& record);  // fsyncs before returning

private:
    std::string path_;
};

}  // namespace ddb
