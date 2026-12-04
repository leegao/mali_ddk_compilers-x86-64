#include "guest_vfs_bridge.hpp"

#include "runtime_config.hpp"

#include <cerrno>
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace mali_bionic::vfs {

GuestVfsBridge &GuestVfsBridge::instance() {
    static GuestVfsBridge *s_bridge = new GuestVfsBridge();
    return *s_bridge;
}

std::string GuestVfsBridge::normalizePath(const std::string &path) {
    if (path.empty()) return {};
    std::string out;
    out.reserve(path.size());
    bool prev_slash = false;
    for (char c : path) {
        if (c == '/') {
            if (!prev_slash) out.push_back('/');
            prev_slash = true;
        } else {
            out.push_back(c);
            prev_slash = false;
        }
    }
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool GuestVfsBridge::canonicalizeRelativeSuffix(const std::string &suffix, std::string &out_rel) {
    std::vector<std::string> parts;
    size_t i = 0;
    const size_t n = suffix.size();
    while (i < n) {
        while (i < n && suffix[i] == '/') ++i;
        if (i >= n) break;
        size_t j = suffix.find('/', i);
        if (j == std::string::npos) j = n;
        std::string seg = suffix.substr(i, j - i);
        i = j;
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (parts.empty()) {
                // Attempted directory traversal escape above the mount root.
                return false;
            }
            parts.pop_back();
        } else {
            parts.push_back(std::move(seg));
        }
    }
    out_rel.clear();
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out_rel.push_back('/');
        out_rel += parts[k];
    }
    return true;
}

bool GuestVfsBridge::isAndroidRestrictedPath(const std::string &norm_path) {
    auto matchesPrefix = [&](const char *pfx) {
        const size_t len = std::strlen(pfx);
        return norm_path == pfx ||
               (norm_path.size() > len && norm_path.compare(0, len, pfx) == 0 && norm_path[len] == '/');
    };
    return matchesPrefix("/vendor") || matchesPrefix("/system") || matchesPrefix("/apex");
}

std::vector<GuestVfsBridge::PrefixMount> GuestVfsBridge::parseEnvOverlays(const std::string &spec) {
    std::vector<PrefixMount> mounts;
    size_t i = 0;
    while (i < spec.size()) {
        size_t colon = spec.find(':', i);
        if (colon == std::string::npos) colon = spec.size();
        std::string entry = spec.substr(i, colon - i);
        i = colon + 1;
        size_t eq = entry.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= entry.size()) continue;
        std::string g = normalizePath(entry.substr(0, eq));
        std::string h = normalizePath(entry.substr(eq + 1));
        if (!g.empty() && !h.empty()) {
            mounts.push_back(PrefixMount{std::move(g), std::move(h)});
        }
    }
    return mounts;
}

void GuestVfsBridge::mountHostPrefix(std::string guest_prefix, std::string host_dir) {
    std::string g = normalizePath(guest_prefix);
    std::string h = normalizePath(host_dir);
    if (g.empty() || h.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto &m : host_mounts_) {
        if (m.guest_prefix == g) {
            m.host_dir = std::move(h);
            return;
        }
    }
    host_mounts_.push_back(PrefixMount{std::move(g), std::move(h)});
}

void GuestVfsBridge::mountVirtualFile(std::string guest_path, std::string content, mode_t mode) {
    std::string g = normalizePath(guest_path);
    if (g.empty()) return;
    VirtualFileEntry entry;
    entry.guest_path = g;
    entry.in_memory_bytes = std::move(content);
    entry.mode = mode;
    std::lock_guard<std::mutex> lk(mu_);
    virtual_files_[std::move(g)] = std::move(entry);
}

void GuestVfsBridge::clearForTests() {
    std::lock_guard<std::mutex> lk(mu_);
    virtual_files_.clear();
    host_mounts_.clear();
}

ResolveResult GuestVfsBridge::resolve(const char *guest_path) const {
    ResolveResult res;
    if (!guest_path || !guest_path[0]) {
        res.action = VfsAction::Passthrough;
        return res;
    }

    const std::string raw(guest_path);
    const std::string norm = normalizePath(raw);

    // 1. Device / kbase passthrough (handled by MaliKbaseBackendOps).
    if (norm == "/dev/mali0" || norm.rfind("/dev/dma_heap/", 0) == 0) {
        res.action = VfsAction::Passthrough;
        return res;
    }

    // 2. Exact virtual file match (check normalized path first).
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto vit = virtual_files_.find(norm);
        if (vit != virtual_files_.end()) {
            res.action = VfsAction::VirtualMemfd;
            res.virtual_bytes = vit->second.in_memory_bytes;
            res.mode = vit->second.mode;
            return res;
        }
    }

    // 3. Longest-prefix host directory mount (programmatic mounts + MALI_VFS_OVERLAY).
    const RuntimeConfig &rcfg = RuntimeConfig::cached();
    std::vector<PrefixMount> env_mounts = parseEnvOverlays(rcfg.vfs_overlay);

    const PrefixMount *best = nullptr;
    size_t best_len = 0;
    PrefixMount best_copy;

    auto considerMount = [&](const PrefixMount &m) {
        const size_t plen = m.guest_prefix.size();
        const bool exact = (norm == m.guest_prefix);
        const bool prefix = (!exact && norm.size() > plen &&
                             norm.compare(0, plen, m.guest_prefix) == 0 && norm[plen] == '/');
        if ((exact || prefix) && plen > best_len) {
            best_len = plen;
            best_copy = m;
            best = &best_copy;
        }
    };

    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &m : host_mounts_) considerMount(m);
    }
    for (const auto &m : env_mounts) considerMount(m);

    if (best != nullptr) {
        const std::string suffix = (norm.size() > best_copy.guest_prefix.size())
                                       ? norm.substr(best_copy.guest_prefix.size() + 1)
                                       : std::string();
        std::string safe_rel;
        if (!canonicalizeRelativeSuffix(suffix, safe_rel)) {
            res.action = VfsAction::DenyEnoent;
            res.err = EACCES;
            return res;
        }
        res.action = VfsAction::HostRedirect;
        res.host_path = safe_rel.empty() ? best_copy.host_dir : (best_copy.host_dir + "/" + safe_rel);
        return res;
    }

    // 4. Default Android-path deny-list when MALI_VFS_STRICT=1 (default on).
    if (rcfg.vfs_strict && isAndroidRestrictedPath(norm)) {
        res.action = VfsAction::DenyEnoent;
        res.err = ENOENT;
        return res;
    }

    res.action = VfsAction::Passthrough;
    return res;
}

int GuestVfsBridge::openResolved(const char *guest_path,
                                 int flags,
                                 mode_t mode,
                                 int dirfd,
                                 bool is_openat) const {
    const ResolveResult r = resolve(guest_path);
    switch (r.action) {
        case VfsAction::VirtualMemfd: {
            int fd = static_cast<int>(::syscall(SYS_memfd_create, "mali_vfs", MFD_CLOEXEC));
            if (fd < 0) return -1;
            const char *data = r.virtual_bytes.data();
            size_t rem = r.virtual_bytes.size();
            while (rem > 0) {
                ssize_t w = ::write(fd, data, rem);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    int saved = errno;
                    ::close(fd);
                    errno = saved;
                    return -1;
                }
                data += w;
                rem -= static_cast<size_t>(w);
            }
            ::lseek(fd, 0, SEEK_SET);
            return fd;
        }
        case VfsAction::HostRedirect:
            return ::open(r.host_path.c_str(), flags, mode);
        case VfsAction::DenyEnoent:
            errno = r.err ? r.err : ENOENT;
            return -1;
        case VfsAction::Passthrough:
            return is_openat ? ::openat(dirfd, guest_path, flags, mode) : ::open(guest_path, flags, mode);
    }
    errno = ENOENT;
    return -1;
}

int GuestVfsBridge::statResolved(const char *guest_path, struct stat *out_st, bool follow_links) const {
    if (!out_st) {
        errno = EFAULT;
        return -1;
    }
    const ResolveResult r = resolve(guest_path);
    switch (r.action) {
        case VfsAction::VirtualMemfd:
            std::memset(out_st, 0, sizeof(*out_st));
            out_st->st_mode = r.mode;
            out_st->st_nlink = 1;
            out_st->st_size = static_cast<off_t>(r.virtual_bytes.size());
            out_st->st_blksize = 4096;
            out_st->st_blocks = (out_st->st_size + 511) / 512;
            return 0;
        case VfsAction::HostRedirect:
            return follow_links ? ::stat(r.host_path.c_str(), out_st) : ::lstat(r.host_path.c_str(), out_st);
        case VfsAction::DenyEnoent:
            errno = r.err ? r.err : ENOENT;
            return -1;
        case VfsAction::Passthrough:
            return follow_links ? ::stat(guest_path, out_st) : ::lstat(guest_path, out_st);
    }
    errno = ENOENT;
    return -1;
}

int GuestVfsBridge::accessResolved(const char *guest_path, int amode) const {
    const ResolveResult r = resolve(guest_path);
    switch (r.action) {
        case VfsAction::VirtualMemfd:
            if ((amode & W_OK) != 0) {
                errno = EACCES;
                return -1;
            }
            return 0;
        case VfsAction::HostRedirect:
            return ::access(r.host_path.c_str(), amode);
        case VfsAction::DenyEnoent:
            errno = r.err ? r.err : ENOENT;
            return -1;
        case VfsAction::Passthrough:
            return ::access(guest_path, amode);
    }
    errno = ENOENT;
    return -1;
}

} // namespace mali_bionic::vfs
