#pragma once

#include "history_crypto.hpp"
#include <glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <sys/random.h>
#include <array>
#include <cctype>
#include <regex>
#include <stdexcept>

namespace history_store {
struct Fd {
    int n;
    explicit Fd(int fd) : n(fd) { if (n < 0) throw std::runtime_error("open failed"); }
    ~Fd() { close(n); }
    Fd(const Fd &) = delete;
};
inline void require(bool ok) { if (!ok) throw std::runtime_error("unsafe or unavailable history store"); }
inline void secure_bzero(void *p, size_t n) {
    volatile unsigned char *v = static_cast<volatile unsigned char *>(p);
    while (n--) *v++ = 0;
}
inline void secure_clear(std::string &s) {
    if (!s.empty()) secure_bzero(s.data(), s.size());
    s.clear();
}
inline std::string lower_copy(const std::string &s) {
    std::string out = s;
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
inline bool looks_secret(const std::string &entry) {
    static const std::regex assign(
        R"((^|[^A-Za-z0-9_])(api[_-]?key|api[_-]?token|access[_-]?token|refresh[_-]?token|auth[_-]?token|password|passwd|secret|private[_-]?key|authorization)\s*[:=]\s*['"]?[A-Za-z0-9+/_=-]{12,})",
        std::regex::icase);
    static const std::regex arg(
        R"((--?(password|passwd|token|api[_-]?key|secret|authorization)\s+[^\s]{8,}))",
        std::regex::icase);
    std::string lower = lower_copy(entry);
    if (lower.find("authorization: bearer ") != std::string::npos) return true;
    if (lower.find("-----begin ") != std::string::npos && lower.find(" private key-----") != std::string::npos)
        return true;
    return std::regex_search(entry, assign) || std::regex_search(entry, arg);
}
inline void write_all(int fd, const std::string &s) {
    for (size_t p = 0; p < s.size();) {
        ssize_t n = write(fd, s.data()+p, s.size()-p);
        if (n < 0 && errno == EINTR) continue;
        require(n > 0); p += n;
    }
}
inline std::string read_all(int fd, size_t limit) {
    std::string s;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        require(n >= 0 && s.size() + n <= limit);
        if (!n) return s;
        s.append(buf, n);
    }
}
inline void check(int fd, bool directory = false) {
    struct stat st{};
    require(fstat(fd, &st) == 0 && st.st_uid == geteuid() && !(st.st_mode & 0077) &&
            (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1));
}
inline void receive(int fd, void *p, size_t n) {
    if (n) require(recv(fd, p, n, MSG_WAITALL) == static_cast<ssize_t>(n));
}
inline void transform(int worker, const std::string &input, std::string &out, bool encrypt) {
    uint32_t size = htonl(input.size());
    write_all(worker, std::string(1, encrypt ? 'E' : 'D') +
              std::string(reinterpret_cast<char*>(&size), sizeof size) + input);
    receive(worker, &size, sizeof size);
    size = ntohl(size);
    require(size <= 16 * 1024 * 1024 + 32);
    out.resize(size);
    receive(worker, out.data(), size);
}
inline int update(int worker, bool append, const std::string &entry, bool *blocked = nullptr) {
    constexpr size_t limit = 16 * 1024 * 1024;
    std::string ciphertext, history;
    auto wipe = [&]() {
        secure_clear(ciphertext);
        secure_clear(history);
    };
    if (blocked) *blocked = false;
    if (append && looks_secret(entry)) {
        if (blocked) *blocked = true;
        return 0;
    }
    try {
        g_autofree char *path = g_build_filename(g_get_user_state_dir(), "terminal9", nullptr);
        require(g_mkdir_with_parents(path, 0700) == 0);
        Fd dir(open(path, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
        check(dir.n, true);
        const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        Fd lock(openat(dir.n, "history.lock", safe | O_RDWR | O_CREAT, 0600));
        check(lock.n); require(flock(lock.n, LOCK_EX) == 0);
        int vault = openat(dir.n, "history.enc", safe | O_RDONLY);
        require(vault >= 0 || errno == ENOENT);
        if (vault >= 0) {
            Fd f(vault); check(f.n); ciphertext = read_all(f.n, limit + 32);
        } else if (!append) { wipe(); return 0; }
        if (vault >= 0) {
            transform(worker, ciphertext, history, false);
            require(!history.empty() && history.back() == '\0');
        }
        if (!append) { write_all(STDOUT_FILENO, history); wipe(); return 0; }
        history += entry;
        history.push_back('\0');
        if (history.size() > limit)
            history.erase(0, history.find('\0', history.size()-limit) + 1);
        transform(worker, history, ciphertext, true);
        g_autofree gchar *tmp = g_build_filename(path, "history.tmp.XXXXXX", nullptr);
        Fd out(g_mkstemp_full(tmp, O_WRONLY | O_CLOEXEC, 0600));
        try {
            write_all(out.n, ciphertext);
            require(fsync(out.n) == 0 && renameat(AT_FDCWD, tmp, dir.n, "history.enc") == 0);
            require(fsync(dir.n) == 0);
        } catch (...) { unlink(tmp); throw; }
        wipe();
        return 0;
    } catch (const std::exception &) {
        wipe();
        fputs("Terminal9: encrypted history unavailable; not falling back to plaintext.\n", stderr);
        return 1;
    }
}
// Files stay user-owned; the authenticated root worker performs only crypto.
inline int session() {
    try {
        require(prctl(PR_SET_DUMPABLE, 0) == 0 && prctl(PR_SET_PDEATHSIG, SIGTERM) == 0);
        std::array<unsigned char, 16> random{};
        require(getrandom(random.data(), random.size(), 0) == static_cast<ssize_t>(random.size()));
        std::array<char, 33> token{};
        for (unsigned i=0; i<random.size(); ++i) snprintf(token.data()+2*i, 3, "%02x", random[i]);
        Fd listener(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_un addr{}; addr.sun_family = AF_UNIX;
        int len = snprintf(addr.sun_path+1, sizeof(addr.sun_path)-1, "terminal9-history-%s", token.data());
        require(bind(listener.n, reinterpret_cast<sockaddr*>(&addr),
                     offsetof(sockaddr_un, sun_path)+1+len)==0 && listen(listener.n, 1)==0);
        write_all(STDOUT_FILENO, std::string(token.data())+"\n");
        secure_bzero(random.data(), random.size());
        secure_bzero(token.data(), token.size());
        // Bash signals successful authentication; cancellation closes stdin.
        require(getchar() == '!');
        Fd worker(accept4(listener.n, nullptr, nullptr, SOCK_CLOEXEC));
        ucred peer{}; socklen_t n=sizeof peer;
        require(getsockopt(worker.n,SOL_SOCKET,SO_PEERCRED,&peer,&n)==0 && peer.uid==0);
        if (update(worker.n, false, {})) return 1;
        write_all(STDOUT_FILENO, std::string(1, '\0')); // end of initial entries
        std::string entry;
        for (int c; (c = getchar()) != EOF;) {
            if (c) {
                require(entry.size() < 1024 * 1024);
                entry.push_back(static_cast<char>(c));
            } else {
                bool blocked = false;
                if (!entry.empty() && update(worker.n, true, entry, &blocked)) return 1;
                if (blocked) {
                    fputs("Terminal9: command looked like a secret and was not saved to encrypted history.\n", stderr);
                }
                secure_clear(entry);
                write_all(STDOUT_FILENO, std::string(1, '\0')); // committed
            }
        }
        secure_clear(entry);
        return 0;
    } catch (const std::exception &) {
        fputs("Terminal9: history remains locked.\n", stderr);
        return 1;
    }
}
}
