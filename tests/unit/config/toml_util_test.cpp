#include "config/toml_util.hpp"

#include <gtest/gtest.h>

#include <sstream>

namespace {

namespace tu = confide::config::toml_util;

toml::value doc(const std::string& text) {
  std::istringstream is(text);
  auto v = tu::parse(is, "test");
  EXPECT_TRUE(v) << v.error().detail;
  return *v;
}

TEST(TomlUtil, ParseSize) {
  EXPECT_EQ(tu::parse_size("1024").value(), 1024u);
  EXPECT_EQ(tu::parse_size("64KiB").value(), 64u << 10);
  EXPECT_EQ(tu::parse_size("512MiB").value(), 512ull << 20);
  EXPECT_EQ(tu::parse_size("2GiB").value(), 2ull << 30);
  EXPECT_EQ(tu::parse_size("2 GiB").value(), 2ull << 30);
  EXPECT_EQ(tu::parse_size("1TiB").value(), 1ull << 40);
  EXPECT_EQ(tu::parse_size("7B").value(), 7u);
  for (const auto* bad : {"", "GiB", "2GB", "2gib", "-1", "1.5GiB", "99999999999TiB"}) {
    EXPECT_FALSE(tu::parse_size(bad)) << bad;
  }
}

TEST(TomlUtil, GetSizeTakesIntegerOrString) {
  auto v = doc("a = 4096\nb = \"16MiB\"\nc = \"lots\"\nd = -5\n");
  std::uint64_t n = 1;
  ASSERT_TRUE(tu::get_size(v, "a", "t", n));
  EXPECT_EQ(n, 4096u);
  ASSERT_TRUE(tu::get_size(v, "b", "t", n));
  EXPECT_EQ(n, 16u << 20);
  ASSERT_TRUE(tu::get_size(v, "missing", "t", n));
  EXPECT_EQ(n, 16u << 20);  // untouched
  EXPECT_FALSE(tu::get_size(v, "c", "t", n));
  EXPECT_FALSE(tu::get_size(v, "d", "t", n));
}

TEST(TomlUtil, StringListsAndNumbers) {
  auto v = doc("l = [\"a\", \"b\"]\nbad = [\"a\", 1]\nf = 0.75\ni = 1\n");
  std::vector<std::string> l;
  ASSERT_TRUE(tu::get(v, "l", "t", l));
  EXPECT_EQ(l, (std::vector<std::string>{"a", "b"}));
  auto bad = tu::get(v, "bad", "t", l);
  ASSERT_FALSE(bad);
  EXPECT_NE(bad.error().detail.find("t.bad[1]"), std::string::npos);
  double d = 0;
  ASSERT_TRUE(tu::get(v, "f", "t", d));
  EXPECT_DOUBLE_EQ(d, 0.75);
  ASSERT_TRUE(tu::get(v, "i", "t", d));
  EXPECT_DOUBLE_EQ(d, 1.0);
}

TEST(TomlUtil, TableArray) {
  auto v = doc("[[route]]\ndestination = \"x\"\n[[route]]\ndestination = \"y\"\n");
  auto routes = tu::table_array(v, "route");
  ASSERT_TRUE(routes);
  EXPECT_EQ(routes->size(), 2u);
  EXPECT_TRUE(tu::table_array(v, "none").value().empty());
  auto notarray = doc("route = 1\n");
  EXPECT_FALSE(tu::table_array(notarray, "route"));
}

}  // namespace
