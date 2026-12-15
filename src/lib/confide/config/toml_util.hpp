#pragma once
// Typed reading of a toml11 document with confide's error messages. Shared
// by the server config (config::Parser) and the edge config (edge::config),
// so both report mistakes the same way. Every getter leaves `out` untouched
// when the key is absent: the defaults stay in the config structs.
//
// Needs toml11: link toml11::toml11 to use it.

#include "common/error.hpp"

#include <toml.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace confide::config::toml_util {

using common::Result;

inline std::unexpected<common::Error> invalid(std::string detail) {
  return std::unexpected(common::Error::make(common::ErrCode::validation, std::move(detail)));
}

// Parses a whole document; `validation` with toml11's message on a syntax
// error. `source_name` shows up in that message.
Result<toml::value> parse(std::istream& is, const std::string& source_name);

// Optional sub-table; nullptr when the section is absent.
Result<const toml::value*> section(const toml::value& tbl, const std::string& key);

// Optional array of tables ([[key]]); empty when absent.
Result<std::vector<const toml::value*>> table_array(const toml::value& tbl, const std::string& key);

// `where` is the section prefix used in error messages.
Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 std::string& out);
Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 bool& out);
Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 double& out);  // integer or float

// Array of strings, e.g. `send_to = ["siteB", "siteC"]`.
Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 std::vector<std::string>& out);

template <class T>
  requires std::is_unsigned_v<T>
Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where, T& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (!v.is_integer()) {
    return invalid(std::format("{}.{}: expected an integer", where, key));
  }
  const auto n = v.as_integer();
  if (n < 0 || static_cast<std::uint64_t>(n) > std::numeric_limits<T>::max()) {
    return invalid(std::format("{}.{}: {} is out of range [0, {}]", where, key, n,
                               std::numeric_limits<T>::max()));
  }
  out = static_cast<T>(n);
  return {};
}

// A path; a relative one is resolved against `base_dir` (the config file's
// directory) unless that is empty.
Result<void> get_path(const toml::value& tbl, const std::string& key, std::string_view where,
                      const std::filesystem::path& base_dir, std::filesystem::path& out);

// A byte count: an integer, or a string such as "512MiB", "2GiB", "64KiB",
// "1024" (binary units B, KiB, MiB, GiB, TiB).
Result<void> get_size(const toml::value& tbl, const std::string& key, std::string_view where,
                      std::uint64_t& out);

// parse_size("2GiB") == 2 << 30; `validation` on anything else.
Result<std::uint64_t> parse_size(std::string_view text);

// Typos like `prot = 8080` would otherwise be silently ignored: appends a
// warning for every key of `tbl` not in `known`.
void warn_unknown(const toml::value& tbl, std::string_view where,
                  std::initializer_list<std::string_view> known, std::vector<std::string>& warnings);

}  // namespace confide::config::toml_util
