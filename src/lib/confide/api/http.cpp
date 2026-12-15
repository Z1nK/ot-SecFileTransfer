#include "api/http.hpp"

#include <utility>

namespace confide::api {

using common::ErrCode;

Response Response::json(http::status status, std::string body) {
  return Response{.status = status, .body = std::move(body)};
}

Response Response::error(const common::Error& err) {
  return Response{.status = status_for(err.code), .body = error_body(err)};
}

Response Response::no_content() {
  return Response{.status = http::status::no_content, .content_type = {}};
}

}  // namespace confide::api
