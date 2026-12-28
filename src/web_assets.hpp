#pragma once

#include <optional>
#include <string_view>

namespace mnemon::embedded {

// A file of web/dist by its path, such as "assets/index.css".
std::optional<std::string_view> web_asset(std::string_view path);

} // namespace mnemon::embedded
