#include "test_pki.hpp"

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <stdexcept>
#include <utility>

namespace confide::test {

namespace fs = std::filesystem;

namespace {

struct PkeyFree {
  void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
struct X509Free {
  void operator()(X509* p) const { X509_free(p); }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;

void check(bool ok, const char* what) {
  if (!ok) {
    throw std::runtime_error(std::string("test PKI: ") + what);
  }
}

// P-256 key; this API works on OpenSSL 1.1.1 (EL8) and 3.x alike.
PkeyPtr new_key() {
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
  check(ctx != nullptr, "EVP_PKEY_CTX_new_id");
  EVP_PKEY* raw = nullptr;
  const bool ok = EVP_PKEY_keygen_init(ctx) > 0
                  && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) > 0
                  && EVP_PKEY_keygen(ctx, &raw) > 0;
  EVP_PKEY_CTX_free(ctx);
  check(ok, "EC key generation");
  return PkeyPtr{raw};
}

void add_ext(X509* cert, X509* issuer, int nid, const std::string& value) {
  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
  X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value.c_str());
  check(ext != nullptr, "X509V3_EXT_conf_nid");
  X509_add_ext(cert, ext, -1);
  X509_EXTENSION_free(ext);
}

int serial_counter = 1;

// Certificate for `key` named `cn`, issued by `issuer` (self-signed when
// issuer is null). `ca` adds CA extensions, otherwise a leaf with `dns`/`eku`.
X509Ptr make(EVP_PKEY* key, const std::string& cn, X509* issuer, EVP_PKEY* issuer_key, bool ca,
             const std::string& dns, const std::string& eku) {
  X509Ptr cert{X509_new()};
  X509_set_version(cert.get(), 2);
  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial_counter++);
  X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
  X509_gmtime_adj(X509_getm_notAfter(cert.get()), 60L * 60 * 24 * 30);
  X509_set_pubkey(cert.get(), key);
  X509_NAME* name = X509_get_subject_name(cert.get());
  X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                             reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);  // NOLINT
  X509* signer = issuer != nullptr ? issuer : cert.get();
  X509_set_issuer_name(cert.get(), X509_get_subject_name(signer));
  if (ca) {
    add_ext(cert.get(), signer, NID_basic_constraints, "critical,CA:TRUE");
    add_ext(cert.get(), signer, NID_key_usage, "critical,keyCertSign,cRLSign");
  } else {
    add_ext(cert.get(), signer, NID_subject_alt_name, "DNS:" + dns);
    add_ext(cert.get(), signer, NID_basic_constraints, "critical,CA:FALSE");
    add_ext(cert.get(), signer, NID_key_usage, "critical,digitalSignature");
    add_ext(cert.get(), signer, NID_ext_key_usage, eku);
  }
  add_ext(cert.get(), signer, NID_subject_key_identifier, "hash");
  check(X509_sign(cert.get(), issuer_key != nullptr ? issuer_key : key, EVP_sha256()) > 0,
        "X509_sign");
  return cert;
}

void write_key(const fs::path& path, EVP_PKEY* key) {
  FILE* f = std::fopen(path.string().c_str(), "w");
  check(f != nullptr, "open key file");
  PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
  std::fclose(f);
}

void write_certs(const fs::path& path, std::initializer_list<X509*> certs) {
  FILE* f = std::fopen(path.string().c_str(), "w");
  check(f != nullptr, "open cert file");
  for (X509* c : certs) {
    PEM_write_X509(f, c);
  }
  std::fclose(f);
}

}  // namespace

struct TestPki::Ca {
  PkeyPtr key;
  X509Ptr cert;
  X509Ptr parent;  // set for a sub-CA: sent along in leaf chains
};

TestPki::TestPki(fs::path dir) : dir_(std::move(dir)) {}
TestPki::~TestPki() = default;

CertFiles TestPki::make_ca(const std::string& name) {
  auto ca = std::make_unique<Ca>();
  ca->key = new_key();
  ca->cert = make(ca->key.get(), "Test " + name, nullptr, nullptr, true, {}, {});
  CertFiles out{.cert = dir_ / (name + ".pem"), .key = dir_ / (name + ".key")};
  write_certs(out.cert, {ca->cert.get()});
  write_key(out.key, ca->key.get());
  cas_[name] = std::move(ca);
  return out;
}

CertFiles TestPki::make_sub_ca(const std::string& name, const std::string& issuer) {
  auto& parent = *cas_.at(issuer);
  auto ca = std::make_unique<Ca>();
  ca->key = new_key();
  ca->cert = make(ca->key.get(), "Test " + name, parent.cert.get(), parent.key.get(), true, {}, {});
  X509_up_ref(parent.cert.get());
  ca->parent.reset(parent.cert.get());
  CertFiles out{.cert = dir_ / (name + ".pem"), .key = dir_ / (name + ".key")};
  write_certs(out.cert, {ca->cert.get()});
  write_key(out.key, ca->key.get());
  cas_[name] = std::move(ca);
  return out;
}

CertFiles TestPki::make_cert(const std::string& name, const std::string& issuer,
                             const std::string& dns, const std::string& eku) {
  auto& ca = *cas_.at(issuer);
  auto key = new_key();
  auto cert = make(key.get(), dns, ca.cert.get(), ca.key.get(), false, dns, eku);
  CertFiles out{.cert = dir_ / (name + ".pem"), .key = dir_ / (name + ".key")};
  if (ca.parent) {
    write_certs(out.cert, {cert.get(), ca.cert.get()});
  } else {
    write_certs(out.cert, {cert.get()});
  }
  write_key(out.key, key.get());
  return out;
}

CertFiles TestPki::make_self_signed(const std::string& name, const std::string& dns,
                                    const std::string& eku) {
  auto key = new_key();
  auto cert = make(key.get(), dns, nullptr, nullptr, false, dns, eku);
  CertFiles out{.cert = dir_ / (name + ".pem"), .key = dir_ / (name + ".key")};
  write_certs(out.cert, {cert.get()});
  write_key(out.key, key.get());
  return out;
}

}  // namespace confide::test
