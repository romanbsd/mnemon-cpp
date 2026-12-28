#pragma once

#include <string>

namespace mnemon {

// Serves the read-only workspace on 127.0.0.1 until SIGINT or SIGTERM. Port 0
// picks a free one. Throws when it cannot listen.
void serve_web(const std::string& data_dir, const std::string& initial_store, const std::string& version, int port);

} // namespace mnemon
