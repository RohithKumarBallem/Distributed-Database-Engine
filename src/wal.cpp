#include "ddb/wal.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstring>
#include <fstream>
#include <stdexcept>

namespace ddb {

uint32_t crc32(const std::string& data) {
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : data) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (~(c & 1u) + 1u));
    }
    return ~c;
}

Wal::Wal(std::string path) : path_(std::move(path)) {}

std::vector<std::string> Wal::replay() {
    std::vector<std::string> out;
    std::ifstream in(path_, std::ios::binary);
    if (!in) return out;
    const std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    while (pos + 8 <= all.size()) {
        uint32_t len = 0, crc = 0;
        std::memcpy(&len, all.data() + pos, 4);
        std::memcpy(&crc, all.data() + pos + 4, 4);
        if (len > all.size() - pos - 8) break;  // torn write
        std::string payload = all.substr(pos + 8, len);
        if (crc32(payload) != crc) break;  // corruption
        out.push_back(std::move(payload));
        pos += 8 + len;
    }
    if (pos < all.size() && ::truncate(path_.c_str(), static_cast<off_t>(pos)) != 0)
        throw std::runtime_error("cannot truncate damaged log " + path_);
    return out;
}

void Wal::append(const std::string& record) {
    const uint32_t len = static_cast<uint32_t>(record.size()), crc = crc32(record);
    std::string frame(reinterpret_cast<const char*>(&len), 4);
    frame.append(reinterpret_cast<const char*>(&crc), 4);
    frame += record;
    const int fd = ::open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0) throw std::runtime_error("cannot open log " + path_);
    const bool ok = ::write(fd, frame.data(), frame.size()) == static_cast<ssize_t>(frame.size()) && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) throw std::runtime_error("cannot write log " + path_);
}

}  // namespace ddb
