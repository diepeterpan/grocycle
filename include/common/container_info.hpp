#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace grocycle {
namespace utils {

struct FileInfoEntry {
    std::string filename;
    int64_t created_ts = 0;
    uint64_t size = 0;
};

struct ContainerResolution {
    std::vector<std::string> container_names;
    std::string warning; // e.g., permission denied
};

/**
 * @brief Get file or directory creation timestamp (birth time via statx, fallback to ctime/mtime).
 */
int64_t get_path_created_time(const std::string &path);

/**
 * @brief Scan a directory (non-recursive) and return up to `limit` largest regular files.
 */
std::vector<FileInfoEntry> get_top_largest_files(const std::string &dir_path, size_t limit = 3);

/**
 * @brief Resolve container name(s) associated with a monitored path:
 *        - /var/lib/docker/containers/<id>...
 *        - /var/lib/containerd/...
 *        - /opt/<name>...
 */
ContainerResolution resolve_containers_for_path(const std::string &path, const std::string &docker_socket);

} // namespace utils
} // namespace grocycle
