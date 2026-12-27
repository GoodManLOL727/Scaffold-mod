#pragma once
#include <link.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace scan {
struct Query { std::vector<int> bytes; std::uintptr_t found = 0; int hits = 0; bool loaded = false; };

inline int visit(dl_phdr_info *info, std::size_t, void *data) {
    auto &q = *static_cast<Query *>(data);
    if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
    q.loaded = true;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X) || !(ph.p_flags & PF_R)) continue;
        auto *base = reinterpret_cast<const std::uint8_t *>(info->dlpi_addr + ph.p_vaddr);
        if (ph.p_memsz < q.bytes.size()) continue;
        // arm64 instructions are 4-byte aligned
        for (std::size_t off = 0; off + q.bytes.size() <= ph.p_memsz; off += 4) {
            std::size_t n = 0;
            while (n < q.bytes.size() && (q.bytes[n] < 0 || base[off + n] == q.bytes[n])) ++n;
            if (n == q.bytes.size()) { q.found = reinterpret_cast<std::uintptr_t>(base + off); ++q.hits; }
        }
    }
    return 1;
}

inline bool gameLoaded() {
    Query q;
    dl_iterate_phdr(visit, &q);
    return q.loaded;
}

// Returns the address only when the pattern matches exactly once.
inline void *find(const char *pattern) {
    Query q;
    std::istringstream in(pattern);
    for (std::string t; in >> t;)
        q.bytes.push_back(t[0] == '?' ? -1 : static_cast<int>(std::strtol(t.c_str(), nullptr, 16)));
    if (q.bytes.empty()) return nullptr;
    dl_iterate_phdr(visit, &q);
    return q.hits == 1 ? reinterpret_cast<void *>(q.found) : nullptr;
}
}
