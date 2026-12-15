#include "net/tls_trust.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <boost/asio/ssl/error.hpp>

#include <ctime>
#include <format>
#include <set>
#include <string_view>
#include <utility>

namespace confide::net {

namespace ssl = boost::asio::ssl;
namespace fs = std::filesystem;
using common::ErrCode;
using common::Error;

namespace {

std::unexpected<Error> fail(ErrCode code, std::string detail) {
  return std::unexpected(Error::make(code, std::move(detail)));
}

template <class T, void (*Free)(T*)>
struct Deleter {
  void operator()(T* p) const { Free(p); }
};
using BioPtr = std::unique_ptr<BIO, Deleter<BIO, BIO_free_all>>;
using X509Ptr = std::unique_ptr<X509, Deleter<X509, X509_free>>;
using StorePtr = std::unique_ptr<X509_STORE, Deleter<X509_STORE, X509_STORE_free>>;
using StoreCtxPtr = std::unique_ptr<X509_STORE_CTX, Deleter<X509_STORE_CTX, X509_STORE_CTX_free>>;

// The last OpenSSL error, for a message; clears the queue.
std::string openssl_error() {
  const unsigned long code = ERR_get_error();  // NOLINT(google-runtime-int): OpenSSL's type
  ERR_clear_error();
  if (code == 0) {
    return "unknown error";
  }
  std::string buf(256, '\0');
  ERR_error_string_n(code, buf.data(), buf.size());
  buf.resize(std::char_traits<char>::length(buf.c_str()));
  return buf;
}

// Every certificate in a PEM file; `io` if none.
Result<std::vector<X509Ptr>> read_pem_certs(const fs::path& path) {
  BioPtr bio{BIO_new_file(path.string().c_str(), "r")};
  if (!bio) {
    ERR_clear_error();
    return fail(ErrCode::io, std::format("{}: cannot be read", path.string()));
  }
  std::vector<X509Ptr> out;
  while (X509* cert = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)) {
    out.emplace_back(cert);
  }
  ERR_clear_error();  // the read past the last certificate
  if (out.empty()) {
    return fail(ErrCode::io, std::format("{}: no PEM certificate in it", path.string()));
  }
  return out;
}

// RFC 2253 subject, e.g. "CN=laptop42.org1.test", for log lines.
std::string subject_of(X509* cert) {
  BioPtr bio{BIO_new(BIO_s_mem())};
  if (!bio || X509_NAME_print_ex(bio.get(), X509_get_subject_name(cert), 0, XN_FLAG_RFC2253) < 0) {
    return "?";
  }
  char* data = nullptr;
  const long len = BIO_get_mem_data(bio.get(), &data);  // NOLINT(google-runtime-int)
  return len > 0 ? std::string(data, static_cast<std::size_t>(len)) : std::string{};
}

// TLS 1.2 or later only, as on the user port.
void harden(ssl::context& ctx) {
  ctx.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2
                  | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1
                  | ssl::context::single_dh_use);
}

Result<void> use_cert_and_key(ssl::context& ctx, const fs::path& cert, const fs::path& key) {
  boost::system::error_code ec;
  ctx.use_certificate_chain_file(cert.string(), ec);
  if (ec) {
    return fail(ErrCode::io, "TLS certificate " + cert.string() + ": " + ec.message());
  }
  ctx.use_private_key_file(key.string(), ssl::context::pem, ec);
  if (ec && ec.category() == boost::asio::error::get_ssl_category()
      && ERR_GET_REASON(static_cast<unsigned long>(ec.value()))  // NOLINT(google-runtime-int)
             == X509_R_KEY_VALUES_MISMATCH) {
    // OpenSSL checks the pair while loading: a readable file, the wrong key.
    return fail(ErrCode::validation, "TLS key " + key.string() + " does not match the certificate "
                                         + cert.string());
  }
  if (ec) {
    return fail(ErrCode::io, "TLS key " + key.string() + ": " + ec.message());
  }
  if (SSL_CTX_check_private_key(ctx.native_handle()) != 1) {
    ERR_clear_error();
    return fail(ErrCode::validation, "TLS key " + key.string() + " does not match the certificate "
                                         + cert.string());
  }
  return {};
}

// A `ca` may be an intermediate (an org's sub-CA for confide machines) or a
// neighbour's own self-signed certificate: either is a trust anchor here,
// without the root above it.
constexpr unsigned long kVerifyFlags = X509_V_FLAG_PARTIAL_CHAIN;  // NOLINT(google-runtime-int)

}  // namespace

struct NeighborTrust::Impl {
  std::vector<TrustedNeighbor> list;
  std::vector<StorePtr> stores;  // stores[i]: only list[i].ca
};

NeighborTrust::NeighborTrust(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
NeighborTrust::~NeighborTrust() = default;

const std::vector<TrustedNeighbor>& NeighborTrust::neighbors() const {
  return impl_->list;
}

Result<std::shared_ptr<const NeighborTrust>> NeighborTrust::create(
    std::vector<TrustedNeighbor> list) {
  if (list.empty()) {
    return fail(ErrCode::validation, "no neighbour to trust");
  }
  auto impl = std::make_unique<Impl>();
  std::set<std::string, std::less<>> names;
  std::set<std::string, std::less<>> cert_names;
  for (const auto& n : list) {
    if (n.name.empty() || n.cert_name.empty() || n.ca.empty()) {
      return fail(ErrCode::validation,
                  std::format("neighbour '{}': name, ca and cert_name are all required", n.name));
    }
    if (!names.insert(n.name).second) {
      return fail(ErrCode::validation, std::format("neighbour '{}' is listed twice", n.name));
    }
    // One certificate name must lead to one neighbour, or identify() could
    // not tell which CA to check against.
    if (!cert_names.insert(n.cert_name).second) {
      return fail(ErrCode::validation,
                  std::format("neighbour '{}': cert_name '{}' is used by another neighbour",
                              n.name, n.cert_name));
    }
    CFD_TRY(certs, read_pem_certs(n.ca));
    StorePtr store{X509_STORE_new()};
    if (!store) {
      return fail(ErrCode::internal, "X509_STORE_new: " + openssl_error());
    }
    for (const auto& c : certs) {
      if (X509_STORE_add_cert(store.get(), c.get()) != 1) {
        return fail(ErrCode::io, std::format("{}: {}", n.ca.string(), openssl_error()));
      }
    }
    X509_STORE_set_flags(store.get(), kVerifyFlags);
    impl->stores.push_back(std::move(store));
  }
  impl->list = std::move(list);
  return std::shared_ptr<const NeighborTrust>(new NeighborTrust(std::move(impl)));
}

Result<void> NeighborTrust::require_client_certificates(ssl::context& ctx) const {
  STACK_OF(X509_NAME)* ca_names = sk_X509_NAME_new_null();
  for (const auto& n : impl_->list) {
    boost::system::error_code ec;
    ctx.load_verify_file(n.ca.string(), ec);
    if (ec) {
      sk_X509_NAME_pop_free(ca_names, X509_NAME_free);
      return fail(ErrCode::io, std::format("{}: {}", n.ca.string(), ec.message()));
    }
    // Tells clients which CAs we accept, so one with several certificates
    // can pick. Duplicates (two neighbours, one CA) are skipped by OpenSSL.
    SSL_add_file_cert_subjects_to_stack(ca_names, n.ca.string().c_str());
  }
  ERR_clear_error();
  SSL_CTX_set_client_CA_list(ctx.native_handle(), ca_names);  // takes ownership
  X509_STORE_set_flags(SSL_CTX_get_cert_store(ctx.native_handle()), kVerifyFlags);
  ctx.set_verify_mode(ssl::verify_peer | ssl::verify_fail_if_no_peer_cert);
  return {};
}

Result<PeerIdentity> NeighborTrust::identify(SSL* ssl) const {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
  X509Ptr cert{SSL_get1_peer_certificate(ssl)};
#else
  X509Ptr cert{SSL_get_peer_certificate(ssl)};
#endif
  if (!cert) {
    return fail(ErrCode::auth, "no client certificate");
  }
  const auto subject = subject_of(cert.get());

  for (std::size_t i = 0; i < impl_->list.size(); ++i) {
    const auto& n = impl_->list[i];
    // SAN only: a name in the CN alone does not count.
    if (X509_check_host(cert.get(), n.cert_name.data(), n.cert_name.size(),
                        X509_CHECK_FLAG_NEVER_CHECK_SUBJECT
                            | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS,
                        nullptr)
        != 1) {
      continue;
    }
    // The handshake accepted any neighbour's CA; this one must have signed it.
    StoreCtxPtr vctx{X509_STORE_CTX_new()};
    if (!vctx
        || X509_STORE_CTX_init(vctx.get(), impl_->stores[i].get(), cert.get(),
                               SSL_get_peer_cert_chain(ssl))
               != 1) {
      return fail(ErrCode::internal, "X509_STORE_CTX: " + openssl_error());
    }
    X509_STORE_CTX_set_purpose(vctx.get(), X509_PURPOSE_SSL_CLIENT);
    if (X509_verify_cert(vctx.get()) != 1) {
      const int err = X509_STORE_CTX_get_error(vctx.get());
      ERR_clear_error();
      return fail(ErrCode::auth,
                  std::format("certificate '{}' names neighbour '{}' but does not verify "
                              "against its CA {}: {}",
                              subject, n.name, n.ca.string(), X509_verify_cert_error_string(err)));
    }
    return PeerIdentity{.neighbor = n.name, .cert_name = n.cert_name};
  }
  return fail(ErrCode::auth,
              std::format("certificate '{}' names no configured neighbour", subject));
}

Result<std::shared_ptr<ssl::context>> make_server_context(const fs::path& cert,
                                                          const fs::path& key) {
  auto ctx = std::make_shared<ssl::context>(ssl::context::tls_server);
  harden(*ctx);
  CFD_TRYV(use_cert_and_key(*ctx, cert, key));
  return ctx;
}

Result<std::unique_ptr<ssl::context>> make_client_context(const std::optional<fs::path>& ca,
                                                          const std::optional<fs::path>& cert,
                                                          const std::optional<fs::path>& key) {
  auto ctx = std::make_unique<ssl::context>(ssl::context::tls_client);
  harden(*ctx);
  ctx->set_verify_mode(ssl::verify_peer);
  boost::system::error_code ec;
  if (ca) {
    ctx->load_verify_file(ca->string(), ec);
    X509_STORE_set_flags(SSL_CTX_get_cert_store(ctx->native_handle()), kVerifyFlags);
  } else {
    ctx->set_default_verify_paths(ec);
  }
  if (ec) {
    return fail(ErrCode::validation, "CA certificates: " + ec.message());
  }
  if (cert.has_value() != key.has_value()) {
    return fail(ErrCode::validation, "a client certificate needs both cert and key");
  }
  if (cert) {
    CFD_TRYV(use_cert_and_key(*ctx, *cert, *key));
  }
  return ctx;
}

Result<std::chrono::system_clock::time_point> certificate_not_after(const fs::path& pem) {
  CFD_TRY(certs, read_pem_certs(pem));
  std::tm tm{};
  if (ASN1_TIME_to_tm(X509_get0_notAfter(certs.front().get()), &tm) != 1) {
    ERR_clear_error();
    return fail(ErrCode::io, pem.string() + ": unreadable notAfter");
  }
#ifdef _WIN32
  return std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
#else
  return std::chrono::system_clock::from_time_t(timegm(&tm));
#endif
}

}  // namespace confide::net
