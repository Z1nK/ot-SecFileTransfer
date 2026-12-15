#pragma once
// What every confide HTTP endpoint shares on the wire: the status for each
// error code, the error body, and the custom headers. Used by the server
// (`api`), by the client and by `confide-edge`, which must answer exactly
// like a server (edge_arch.md E-7) without linking `api`.
#include "common/error.hpp"

#include <boost/beast/http/status.hpp>

#include <string>
#include <string_view>

namespace confide::net {

// Header carrying the client's SHA-256 of an uploaded file, and the stored
// digest on a download.
inline constexpr std::string_view kChecksumHeader = "X-Checksum-SHA256";

// Resumable uploads (FR-15): size of the whole file, and where the body of
// this request starts in it (0 if absent).
inline constexpr std::string_view kUploadLengthHeader = "X-Upload-Length";
inline constexpr std::string_view kUploadOffsetHeader = "X-Upload-Offset";

// Edge relay (edge_arch.md §4.1): final server of a pushed transaction, set
// by the sending server and never changed; edges that relayed the request,
// each one appending its name; version of these headers.
inline constexpr std::string_view kDestinationHeader = "X-Confide-Destination";
inline constexpr std::string_view kViaHeader = "X-Confide-Via";
inline constexpr std::string_view kRelayHeader = "X-Confide-Relay";
inline constexpr std::string_view kRelayVersion = "1";

// HTTP status for each error code, as documented in common/error.hpp.
boost::beast::http::status status_for(common::ErrCode code);

// {"error":"<to_string(code)>","detail":"..."}. Body of every error response.
std::string error_body(const common::Error& err);

}  // namespace confide::net
