#pragma once

#include <chrono>
#include <string>

namespace mnemon {

struct HttpReply {
  int status{0};
  std::string body;
};

// POSTs JSON to a full URL within one overall timeout. Throws "context deadline
// exceeded" or "<what> request failed": transport errors can carry the URL and
// its credentials, so their text is dropped.
HttpReply post_model_json(const std::string& url, const std::string& api_key, const std::string& body,
                          std::chrono::milliseconds timeout, const std::string& what);

// Go-style duration ("15s", "1m30s") from an environment variable. Warns and
// uses 15 seconds when it is invalid.
std::chrono::milliseconds model_timeout_from_env(const char* name);

} // namespace mnemon
