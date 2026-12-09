// ddb: SQL shell (stdin) or TCP server (--listen PORT) over a replicated, sharded cluster.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <cstring>
#include <iostream>
#include <sstream>
#include <thread>

#include "ddb/cluster.hpp"

namespace {

std::string run(ddb::Cluster& c, const std::string& line) {
    std::ostringstream os;
    try {
        if (line.rfind("CREATE ", 0) == 0) {  // CREATE name col,col[,..] [index_col]
            std::istringstream in(line.substr(7));
            std::string name, cols, index, col;
            in >> name >> cols >> index;
            std::vector<std::string> names;
            std::istringstream cs(cols);
            while (std::getline(cs, col, ',')) names.push_back(col);
            c.create_table(name, names, index);
            return "ok\n";
        }
        const auto r = c.execute(line);
        for (size_t i = 0; i < r.columns.size(); ++i) os << (i ? "\t" : "") << r.columns[i];
        os << "\n";
        for (const auto& row : r.rows) {
            for (size_t i = 0; i < row.size(); ++i) os << (i ? "\t" : "") << row[i];
            os << "\n";
        }
    } catch (const std::exception& e) {
        os << "error: " << e.what() << "\n";
    }
    return os.str();
}

void serve_client(ddb::Cluster& c, int fd) {
    std::string buf;
    char tmp[4096];
    for (ssize_t n; (n = ::read(fd, tmp, sizeof tmp)) > 0;) {
        buf.append(tmp, static_cast<size_t>(n));
        for (size_t nl; (nl = buf.find('\n')) != std::string::npos;) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const std::string reply = run(c, line) + "\n";
            if (::write(fd, reply.data(), reply.size()) < 0) { ::close(fd); return; }
        }
        if (buf.size() > 1 << 20) break;  // refuse unbounded lines
    }
    ::close(fd);
}

}  // namespace

int main(int argc, char** argv) {
    std::string dir = "data", host = "127.0.0.1";
    int port = 0, shards = 3, replicas = 3;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--data") dir = v;
        else if (k == "--listen") port = std::stoi(v);
        else if (k == "--host") host = v;
        else if (k == "--shards") shards = std::stoi(v);
        else if (k == "--replicas") replicas = std::stoi(v);
    }
    ddb::Cluster cluster(dir, shards, replicas);
    for (int s = 0; s < cluster.shards(); ++s) cluster.shard(s).step(100);  // elect leaders, replay logs

    if (!port) {
        for (std::string line; std::getline(std::cin, line);)
            if (!line.empty()) std::cout << run(cluster, line) << std::flush;
        return 0;
    }
    std::signal(SIGPIPE, SIG_IGN);
    const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        ::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(srv, 64) != 0) {
        std::perror("listen");
        return 1;
    }
    std::cerr << "ddb listening on " << host << ":" << port << "\n";
    for (;;) {
        const int fd = ::accept(srv, nullptr, nullptr);
        if (fd >= 0) std::thread(serve_client, std::ref(cluster), fd).detach();
    }
}
