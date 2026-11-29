#include "common/container_info.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace grocycle {
namespace utils {

int64_t get_path_created_time(const std::string &path) {
#ifdef STATX_BTIME
    struct statx stx{};
    if (statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW, STATX_BTIME | STATX_CTIME | STATX_MTIME, &stx) == 0) {
        if (stx.stx_mask & STATX_BTIME) {
            return static_cast<int64_t>(stx.stx_btime.tv_sec);
        }
        if (stx.stx_mask & STATX_CTIME) {
            return static_cast<int64_t>(stx.stx_ctime.tv_sec);
        }
        if (stx.stx_mask & STATX_MTIME) {
            return static_cast<int64_t>(stx.stx_mtime.tv_sec);
        }
    }
#endif
    struct stat st{};
    if (lstat(path.c_str(), &st) == 0) {
        return static_cast<int64_t>(st.st_ctime != 0 ? st.st_ctime : st.st_mtime);
    }
    return 0;
}

std::vector<FileInfoEntry> get_top_largest_files(const std::string &dir_path, size_t limit) {
    std::vector<FileInfoEntry> files;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir_path, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        std::error_code f_ec;
        if (entry.is_regular_file(f_ec) && !f_ec) {
            uint64_t sz = entry.file_size(f_ec);
            if (!f_ec) {
                FileInfoEntry info;
                info.filename = entry.path().filename().string();
                info.size = sz;
                info.created_ts = get_path_created_time(entry.path().string());
                files.push_back(std::move(info));
            }
        }
    }
    std::sort(files.begin(), files.end(),
              [](const FileInfoEntry &a, const FileInfoEntry &b) { return a.size > b.size; });
    if (files.size() > limit) {
        files.resize(limit);
    }
    return files;
}

namespace {

std::string strip_leading_slash(const std::string &name) {
    if (!name.empty() && name[0] == '/') {
        return name.substr(1);
    }
    return name;
}

bool starts_with(const std::string &str, const std::string &prefix) {
    return str.size() >= prefix.size() && str.compare(0, prefix.size(), prefix) == 0;
}

std::string query_docker_socket(const std::string &socket_path, const std::string &http_path, std::string &warning) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return "";
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return "";
    }
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        if (errno == EACCES || errno == EPERM) {
            warning = "Permission denied accessing " + socket_path + " (run as root or add user to docker group)";
        }
        close(fd);
        return "";
    }

    std::string req = "GET " + http_path + " HTTP/1.0\r\nHost: localhost\r\n\r\n";
    ssize_t sent = send(fd, req.data(), req.size(), 0);
    if (sent < 0) {
        close(fd);
        return "";
    }

    std::string response;
    std::array<char, 8192> buf{};
    ssize_t n = 0;
    while ((n = recv(fd, buf.data(), buf.size(), 0)) > 0) {
        response.append(buf.data(), static_cast<size_t>(n));
    }
    close(fd);

    auto pos = response.find("\r\n\r\n");
    if (pos == std::string::npos) {
        return "";
    }
    return response.substr(pos + 4);
}

bool command_exists(const char *cmd) {
    std::string check = std::string("command -v ") + cmd + " >/dev/null 2>&1";
    return system(check.c_str()) == 0;
}

std::string run_command_capture(const std::string &cmd, int &exit_code) {
    std::string output;
    FILE *pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        exit_code = -1;
        return "";
    }
    std::array<char, 1024> buf{};
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
        output += buf.data();
    }
    int status = pclose(pipe);
    exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return output;
}

void add_unique(std::vector<std::string> &vec, const std::string &val) {
    if (!val.empty() && std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(val);
    }
}

} // namespace

ContainerResolution resolve_containers_for_path(const std::string &raw_path, const std::string &docker_socket) {
    ContainerResolution res;

    // Strip CONTAINER_MONITOR_PATH (e.g. /monitored) when running inside Docker Compose
    std::string path = raw_path;
    if (const char *cmp = std::getenv("CONTAINER_MONITOR_PATH")) {
        std::string prefix(cmp);
        if (!prefix.empty() && prefix != "/" && starts_with(path, prefix)) {
            path = path.substr(prefix.size());
            if (path.empty()) {
                path = "/";
            }
        }
    }

    bool is_docker_containers = starts_with(path, "/var/lib/docker/containers/");
    bool is_docker_volumes = starts_with(path, "/var/lib/docker/volumes/");
    bool is_containerd = starts_with(path, "/var/lib/containerd/");
    bool is_opt = starts_with(path, "/opt/");

    if (!is_docker_containers && !is_docker_volumes && !is_containerd && !is_opt) {
        return res;
    }

    // 1. Query Docker socket if it exists
    if (!docker_socket.empty() && access(docker_socket.c_str(), F_OK) == 0) {
        std::string body = query_docker_socket(docker_socket, "/containers/json?all=1", res.warning);
        if (!body.empty()) {
            try {
                json containers = json::parse(body);
                if (containers.is_array()) {
                    for (const auto &c : containers) {
                        std::string cid = c.value("Id", "");
                        std::string cname;
                        if (c.contains("Names") && c["Names"].is_array() && !c["Names"].empty()) {
                            cname = strip_leading_slash(c["Names"][0].get<std::string>());
                        } else if (!cid.empty()) {
                            cname = cid.substr(0, std::min<size_t>(12, cid.size()));
                        }

                        if (is_docker_containers) {
                            const std::string prefix = "/var/lib/docker/containers/";
                            std::string rest = path.substr(prefix.size());
                            auto slash = rest.find('/');
                            std::string dir_id = (slash == std::string::npos) ? rest : rest.substr(0, slash);
                            if (!dir_id.empty() && !cid.empty() && starts_with(cid, dir_id)) {
                                add_unique(res.container_names, cname);
                            }
                        } else if (is_docker_volumes) {
                            const std::string prefix = "/var/lib/docker/volumes/";
                            std::string rest = path.substr(prefix.size());
                            auto slash = rest.find('/');
                            std::string vol_name = (slash == std::string::npos) ? rest : rest.substr(0, slash);
                            if (!vol_name.empty() && c.contains("Mounts") && c["Mounts"].is_array()) {
                                for (const auto &m : c["Mounts"]) {
                                    std::string mname = m.value("Name", "");
                                    std::string msrc = m.value("Source", "");
                                    if (mname == vol_name || (!msrc.empty() && starts_with(path, msrc))) {
                                        add_unique(res.container_names, cname);
                                    }
                                }
                            }
                        } else if (is_opt) {
                            if (c.contains("Mounts") && c["Mounts"].is_array()) {
                                for (const auto &m : c["Mounts"]) {
                                    std::string src = m.value("Source", "");
                                    if (!src.empty() && (starts_with(path, src) || starts_with(src, path))) {
                                        add_unique(res.container_names, cname);
                                    }
                                }
                            }
                        } else if (is_containerd) {
                            if (!cid.empty() && path.find(cid) != std::string::npos) {
                                add_unique(res.container_names, cname);
                            }
                        }
                    }
                }
            } catch (...) {
                // Ignore JSON parse errors
            }
        }
    }

    // 1b. If Docker socket was queried without error for a container/volume path and nothing matched, mark as dangling
    if ((is_docker_containers || is_docker_volumes) && res.container_names.empty() && res.warning.empty() &&
        !docker_socket.empty() && access(docker_socket.c_str(), F_OK) == 0) {
        add_unique(res.container_names, "[Dangling / Unused]");
    }

    // 2. Fallback for /var/lib/containerd/ (blobs, snapshots, runtime tasks)
    if (is_containerd && res.container_names.empty()) {
        // Check /proc/mounts for active overlayfs snapshots/<id>/fs
        auto snap_pos = path.find("/snapshots/");
        if (snap_pos != std::string::npos) {
            std::string rest = path.substr(snap_pos + 11);
            auto slash = rest.find('/');
            std::string snap_id = (slash == std::string::npos) ? rest : rest.substr(0, slash);
            if (!snap_id.empty()) {
                int rc = 0;
                std::string mounts =
                    run_command_capture("grep 'snapshots/" + snap_id + "/fs' /proc/mounts 2>/dev/null", rc);
                if (!mounts.empty()) {
                    bool matched_container = false;
                    if (!docker_socket.empty() && access(docker_socket.c_str(), F_OK) == 0) {
                        std::string c_body = query_docker_socket(docker_socket, "/containers/json", res.warning);
                        if (!c_body.empty()) {
                            try {
                                json containers = json::parse(c_body);
                                if (containers.is_array()) {
                                    std::string needle = "snapshots/" + snap_id + "/fs";
                                    for (const auto &c : containers) {
                                        std::string cid = c.value("Id", "");
                                        if (cid.empty()) {
                                            continue;
                                        }
                                        std::string dummy_warn;
                                        std::string insp =
                                            query_docker_socket(docker_socket, "/containers/" + cid + "/json", dummy_warn);
                                        if (insp.find(needle) != std::string::npos) {
                                            std::string cname = cid.substr(0, std::min<size_t>(12, cid.size()));
                                            if (c.contains("Names") && c["Names"].is_array() && !c["Names"].empty()) {
                                                cname = strip_leading_slash(c["Names"][0].get<std::string>());
                                            }
                                            add_unique(res.container_names, cname);
                                            matched_container = true;
                                        }
                                    }
                                }
                            } catch (...) {
                            }
                        }
                    }
                    if (!matched_container) {
                        add_unique(res.container_names, "active-overlay-snapshot:" + snap_id);
                    }
                } else {
                    add_unique(res.container_names, "[Inactive/Stopped Layer or Dangling Snapshot]");
                }
            }
        }

        // Check blobs/sha256/<digest> against cached Docker/containerd image manifests
        auto blob_pos = path.find("/blobs/sha256/");
        if (blob_pos != std::string::npos) {
            static bool s_blob_cache_loaded = false;
            static std::unordered_map<std::string, std::vector<std::string>> s_blob_to_images;

            if (!s_blob_cache_loaded) {
                s_blob_cache_loaded = true;
                std::unordered_map<std::string, std::vector<std::string>> config_to_tags;
                if (!docker_socket.empty() && access(docker_socket.c_str(), F_OK) == 0) {
                    std::string img_body = query_docker_socket(docker_socket, "/images/json?all=1", res.warning);
                    if (!img_body.empty()) {
                        try {
                            json imgs = json::parse(img_body);
                            if (imgs.is_array()) {
                                for (const auto &img : imgs) {
                                    std::string iid = img.value("Id", "");
                                    if (iid.empty()) {
                                        continue;
                                    }
                                    std::string tag = iid.substr(0, std::min<size_t>(19, iid.size()));
                                    if (img.contains("RepoTags") && img["RepoTags"].is_array() &&
                                        !img["RepoTags"].empty()) {
                                        tag = img["RepoTags"][0].get<std::string>();
                                    }
                                    config_to_tags[iid].push_back(tag);
                                    s_blob_to_images[iid].push_back(tag);
                                }
                            }
                        } catch (...) {
                        }
                    }
                }

                // Scan small JSON manifest blobs (< 64 KiB) in blobs/sha256 to map layers -> image tags
                auto raw_blob_pos = raw_path.find("/blobs/sha256/");
                std::string blobs_dir = (raw_blob_pos != std::string::npos) ? raw_path.substr(0, raw_blob_pos + 14)
                                                                            : path.substr(0, blob_pos + 14);
                std::error_code ec;
                for (const auto &entry :
                     fs::directory_iterator(blobs_dir, fs::directory_options::skip_permission_denied, ec)) {
                    if (ec) {
                        break;
                    }
                    std::error_code f_ec;
                    if (!entry.is_regular_file(f_ec) || f_ec) {
                        continue;
                    }
                    uint64_t sz = entry.file_size(f_ec);
                    if (f_ec || sz == 0 || sz > 65536) {
                        continue;
                    }
                    std::ifstream ifs(entry.path());
                    if (!ifs.is_open()) {
                        continue;
                    }
                    try {
                        json m = json::parse(ifs);
                        if (m.contains("config") && m["config"].is_object() && m.contains("layers") &&
                            m["layers"].is_array()) {
                            std::string cfg_digest = m["config"].value("digest", "");
                            auto it = config_to_tags.find(cfg_digest);
                            if (it != config_to_tags.end()) {
                                for (const auto &layer : m["layers"]) {
                                    std::string l_digest = layer.value("digest", "");
                                    if (!l_digest.empty()) {
                                        for (const auto &t : it->second) {
                                            add_unique(s_blob_to_images[l_digest], t);
                                        }
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }
                }
            }

            std::string rest = path.substr(blob_pos + 14);
            auto slash = rest.find('/');
            std::string digest = (slash == std::string::npos) ? rest : rest.substr(0, slash);
            if (!digest.empty()) {
                std::string key = starts_with(digest, "sha256:") ? digest : ("sha256:" + digest);
                auto it = s_blob_to_images.find(key);
                if (it != s_blob_to_images.end()) {
                    for (const auto &t : it->second) {
                        add_unique(res.container_names, "image:" + t);
                    }
                } else if (res.warning.empty()) {
                    add_unique(res.container_names, "[Dangling / Untagged Layer or BuildKit Cache]");
                }
            }
        }

        if (command_exists("crictl")) {
            int rc = 0;
            std::string out = run_command_capture("crictl ps -a -o json 2>&1", rc);
            if (rc != 0 && (out.find("permission denied") != std::string::npos ||
                            out.find("Permission denied") != std::string::npos)) {
                res.warning = "Permission denied running crictl (run as root for containerd info)";
            } else if (rc == 0 && !out.empty()) {
                try {
                    json j = json::parse(out);
                    if (j.contains("containers") && j["containers"].is_array()) {
                        for (const auto &c : j["containers"]) {
                            std::string cid = c.value("id", "");
                            if (!cid.empty() && path.find(cid) != std::string::npos) {
                                std::string cname = c.contains("metadata") ? c["metadata"].value("name", cid) : cid;
                                add_unique(res.container_names, cname);
                            }
                        }
                    }
                } catch (...) {
                }
            }
        } else if (command_exists("ctr")) {
            int rc = 0;
            std::string out = run_command_capture("ctr -n k8s.io containers ls -q 2>&1", rc);
            if (rc != 0 && (out.find("permission denied") != std::string::npos ||
                            out.find("Permission denied") != std::string::npos)) {
                res.warning = "Permission denied running ctr (run as root for containerd info)";
            } else if (rc == 0 && !out.empty()) {
                std::istringstream iss(out);
                std::string cid;
                while (std::getline(iss, cid)) {
                    if (!cid.empty() && path.find(cid) != std::string::npos) {
                        add_unique(res.container_names, cid);
                    }
                }
            }
        }
    }

    return res;
}

} // namespace utils
} // namespace grocycle
