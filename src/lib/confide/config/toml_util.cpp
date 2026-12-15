#include "config/toml_util.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>

namespace confide::config::toml_util {

namespace fs = std::filesystem;

Result<toml::value> parse(std::istream& is, const std::string& source_name) {
  auto parsed = toml::try_parse(is, source_name);
  if (parsed.is_err()) {
    std::string detail;
    for (const auto& e : parsed.unwrap_err()) {
      detail += toml::format_error(e);
    }
    return invalid(std::move(detail));
  }
  return std::move(parsed.unwrap());
}

Result<const toml::value*> section(const toml::value& tbl, const std::string& key) {
  if (!tbl.contains(key)) {
    return nullptr;
  }
  const auto& v = tbl.at(key);
  if (!v.is_table()) {
    return invalid(std::format("{}: expected a table", key));
  }
  return &v;
}

Result<std::vector<const toml::value*>> table_array(const toml::value& tbl,
                                                    const std::string& key) {
  std::vector<const toml::value*> out;
  if (!tbl.contains(key)) {
    return out;
  }
  const auto& v = tbl.at(key);
  if (!v.is_array()) {
    return invalid(std::format("{}: expected an array of tables ([[{}]])", key, key));
  }
  std::size_t i = 0;
  for (const auto& item : v.as_array()) {
    if (!item.is_table()) {
      return invalid(std::format("{}[{}]: expected a table", key, i));
    }
    out.push_back(&item);
    ++i;
  }
  return out;
}

Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 std::string& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (!v.is_string()) {
    return invalid(std::format("{}.{}: expected a string", where, key));
  }
  out = v.as_string();
  return {};
}

Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 bool& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (!v.is_boolean()) {
    return invalid(std::format("{}.{}: expected true or false", where, key));
  }
  out = v.as_boolean();
  return {};
}

Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 double& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (v.is_floating()) {
    out = v.as_floating();
  } else if (v.is_integer()) {
    out = static_cast<double>(v.as_integer());
  } else {
    return invalid(std::format("{}.{}: expected a number", where, key));
  }
  return {};
}

Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                 std::vector<std::string>& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (!v.is_array()) {
    return invalid(std::format("{}.{}: expected an array of strings", where, key));
  }
  std::vector<std::string> list;
  std::size_t i = 0;
  for (const auto& item : v.as_array()) {
    if (!item.is_string()) {
      return invalid(std::format("{}.{}[{}]: expected a string", where, key, i));
    }
    list.push_back(item.as_string());
    ++i;
  }
  out = std::move(list);
  return {};
}

Result<void> get_path(const toml::value& tbl, const std::string& key, std::string_view where,
                      const fs::path& base_dir, fs::path& out) {
  std::string s;
  if (auto r = get(tbl, key, where, s); !r) {
    return r;
  }
  if (!s.empty()) {
    fs::path p(s);
    out = (p.is_relative() && !base_dir.empty()) ? (base_dir / p).lexically_normal() : p;
  }
  return {};
}

Result<std::uint64_t> parse_size(std::string_view text) {
  const auto bad = [&] {
    return invalid(std::format("'{}' is not a size (e.g. 1024, \"64KiB\", \"512MiB\", \"2GiB\")",
                               text));
  };
  std::uint64_t n = 0;
  const auto* begin = text.data();
  const auto* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, n);
  if (ec != std::errc{} || ptr == begin) {
    return bad();
  }
  std::string_view unit{ptr, static_cast<std::size_t>(end - ptr)};
  while (!unit.empty() && unit.front() == ' ') {
    unit.remove_prefix(1);
  }
  constexpr std::array<std::pair<std::string_view, unsigned>, 6> kUnits{{
      {"", 0}, {"B", 0}, {"KiB", 10}, {"MiB", 20}, {"GiB", 30}, {"TiB", 40}}};
  const auto* it = std::ranges::find(kUnits, unit, &std::pair<std::string_view, unsigned>::first);
  if (it == kUnits.end()) {
    return bad();
  }
  if (it->second != 0 && n > (std::numeric_limits<std::uint64_t>::max() >> it->second)) {
    return bad();
  }
  return n << it->second;
}

Result<void> get_size(const toml::value& tbl, const std::string& key, std::string_view where,
                      std::uint64_t& out) {
  if (!tbl.contains(key)) {
    return {};
  }
  const auto& v = tbl.at(key);
  if (v.is_integer()) {
    if (v.as_integer() < 0) {
      return invalid(std::format("{}.{}: must not be negative", where, key));
    }
    out = static_cast<std::uint64_t>(v.as_integer());
    return {};
  }
  if (!v.is_string()) {
    return invalid(std::format("{}.{}: expected a size such as \"512MiB\"", where, key));
  }
  auto n = parse_size(v.as_string());
  if (!n) {
    return invalid(std::format("{}.{}: {}", where, key, n.error().detail));
  }
  out = *n;
  return {};
}

void warn_unknown(const toml::value& tbl, std::string_view where,
                  std::initializer_list<std::string_view> known,
                  std::vector<std::string>& warnings) {
  for (const auto& [k, _] : tbl.as_table()) {
    if (std::ranges::find(known, k) == known.end()) {
      warnings.push_back(std::format("{}{}: unknown key, ignored", where, k));
    }
  }
}

}  // namespace confide::config::toml_util
