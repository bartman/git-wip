#pragma once

// fs_watch.hpp — thin Linux inotify wrapper used by `git-wip watch`.
//
// Watches regular files and directories, maps watch descriptors back to
// paths, and drains events with a poll()-based wait.  Linux-only; the whole
// git-wip CI matrix (Debian/Ubuntu/Fedora/Arch/NixOS) is Linux.

#ifndef __linux__
#error "fs_watch.hpp requires Linux (inotify)"
#endif

#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// FsWatchEvent — one raw inotify event, with the watched path resolved.
// ---------------------------------------------------------------------------
struct FsWatchEvent {
    std::string path;       // the path that was passed to inotify_add_watch
    std::string name;       // event name (basename), empty for the watch itself
    uint32_t    mask = 0;   // IN_* bits
};

// ---------------------------------------------------------------------------
// FsWatch
// ---------------------------------------------------------------------------
class FsWatch {
public:
    // Event masks used by cmd_watch.
    static constexpr uint32_t kFileMask =
        IN_CLOSE_WRITE | IN_MODIFY | IN_MOVED_TO;
    static constexpr uint32_t kDirMask =
        IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF;

    FsWatch() : m_fd(-1) {}
    ~FsWatch() { close(); }

    FsWatch(const FsWatch &) = delete;
    FsWatch &operator=(const FsWatch &) = delete;

    bool open() {
        m_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        return m_fd >= 0;
    }

    void close() {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        m_wd_to_path.clear();
        m_path_to_wds.clear();
    }

    int fd() const { return m_fd; }

    // Add a watch.  Returns the watch descriptor, or -1 on error.
    // Re-adding the same path+mask is safe: inotify deduplicates and
    // returns the existing watch descriptor.
    int add(const std::string &path, uint32_t mask) {
        if (m_fd < 0)
            return -1;
        int wd = inotify_add_watch(m_fd, path.c_str(), mask);
        if (wd < 0)
            return -1;
        if (m_wd_to_path.find(wd) == m_wd_to_path.end()) {
            m_wd_to_path[wd] = path;
            m_path_to_wds[path].push_back(wd);
        }
        return wd;
    }

    // Remove every watch registered for `path` (file and/or dir).
    void remove_path(const std::string &path) {
        auto it = m_path_to_wds.find(path);
        if (it == m_path_to_wds.end())
            return;
        for (int wd : it->second) {
            inotify_rm_watch(m_fd, wd);
            m_wd_to_path.erase(wd);
        }
        m_path_to_wds.erase(it);
    }

    bool watching(const std::string &path) const {
        return m_path_to_wds.contains(path);
    }

    // Wait up to timeout_ms (-1 = block forever) for events.
    // Drains the kernel queue and returns all events found.
    // Sets overflow() when the kernel queue overran (IN_Q_OVERFLOW) — the
    // caller should rebuild its watch set.
    std::vector<FsWatchEvent> wait(int timeout_ms) {
        std::vector<FsWatchEvent> events;
        if (m_fd < 0)
            return events;

        pollfd pfd{.fd = m_fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc <= 0)
            return events;

        // Large buffer: inotify events can be numerous during a big checkout.
        static constexpr size_t kBufSize = 1 << 16;
        alignas(struct inotify_event) char buf[kBufSize];

        for (;;) {
            ssize_t n = read(m_fd, buf, sizeof(buf));
            if (n < 0) {
                // EAGAIN: queue drained (fd is O_NONBLOCK)
                break;
            }
            if (n == 0)
                break;

            ssize_t off = 0;
            while (off < n) {
                auto *ev = reinterpret_cast<struct inotify_event *>(buf + off);

                if (ev->mask & IN_Q_OVERFLOW) {
                    m_overflow = true;
                } else {
                    // Resolve the path *before* any IN_IGNORED cleanup so the
                    // caller still learns which path was affected.
                    FsWatchEvent e;
                    e.mask = ev->mask;
                    auto it = m_wd_to_path.find(ev->wd);
                    if (it != m_wd_to_path.end()) {
                        e.path = it->second;
                        if (ev->len > 0 && ev->name[0] != '\0')
                            e.name = ev->name;
                        events.push_back(std::move(e));
                    }
                    // else: watch already gone; drop the event

                    if (ev->mask & IN_IGNORED)
                        forget_wd(ev->wd); // kernel dropped the watch
                }
                off += sizeof(struct inotify_event) + ev->len;
            }
        }
        return events;
    }

    bool overflow() const { return m_overflow; }
    void clear_overflow() { m_overflow = false; }

private:
    void forget_wd(int wd) {
        auto it = m_wd_to_path.find(wd);
        if (it == m_wd_to_path.end())
            return;
        auto pit = m_path_to_wds.find(it->second);
        if (pit != m_path_to_wds.end()) {
            auto &v = pit->second;
            std::erase(v, wd);
            if (v.empty())
                m_path_to_wds.erase(pit);
        }
        m_wd_to_path.erase(it);
    }

    int m_fd;
    bool m_overflow = false;
    std::unordered_map<int, std::string> m_wd_to_path;
    std::unordered_map<std::string, std::vector<int>> m_path_to_wds;
};