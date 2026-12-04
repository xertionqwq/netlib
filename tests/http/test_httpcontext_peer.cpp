#include "netlib/http/httpContext.h"

#include <any>

bool parseHttpInPeer(std::any& context, netlib::Buffer* input, netlib::Timestamp time) {
    auto* parser = std::any_cast<netlib::http::HttpContext>(&context);
    return parser && parser->parseRequest(input, time);
}
