#pragma once
// Test-only PKI: CAs and certificates generated with OpenSSL into a folder,
// like the script in edge_arch.md Appendix A.1. P-256 keys, SAN = DNS name.

#include <filesystem>
#include <map>
#include <memory>
#include <string>

namespace confide::test {

struct CertFiles {
  std::filesystem::path cert;  // PEM; chain (leaf first) if issued by a sub-CA
  std::filesystem::path key;
};

class TestPki {
public:
  // Files go into `dir`, which must exist.
  explicit TestPki(std::filesystem::path dir);
  ~TestPki();
  TestPki(const TestPki&) = delete;
  TestPki& operator=(const TestPki&) = delete;
  TestPki(TestPki&&) = delete;
  TestPki& operator=(TestPki&&) = delete;

  // Self-signed root CA `<name>.pem` / `<name>.key`.
  CertFiles make_ca(const std::string& name);

  // Intermediate CA signed by `issuer`.
  CertFiles make_sub_ca(const std::string& name, const std::string& issuer);

  // Leaf certificate for `dns`, signed by `issuer` (a CA made above), with
  // extendedKeyUsage `eku` ("serverAuth,clientAuth", "serverAuth", ...).
  // If `issuer` is a sub-CA, the cert file holds leaf + sub-CA.
  CertFiles make_cert(const std::string& name, const std::string& issuer, const std::string& dns,
                      const std::string& eku = "serverAuth,clientAuth");

  // Self-signed leaf (no CA), for pinning one machine.
  CertFiles make_self_signed(const std::string& name, const std::string& dns,
                             const std::string& eku = "serverAuth,clientAuth");

  const std::filesystem::path& dir() const { return dir_; }

private:
  struct Ca;
  std::filesystem::path dir_;
  std::map<std::string, std::unique_ptr<Ca>> cas_;
};

}  // namespace confide::test
