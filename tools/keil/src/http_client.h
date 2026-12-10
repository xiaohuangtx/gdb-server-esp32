#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <string>
#include <vector>

/**
 * HTTP/1.1 requests to the debugger's web server (its admin API), one
 * connection each.
 */
namespace http {

struct Response {
    int status = 0;  // e.g. 200, 401
    std::string body;
};

// headers: complete lines without CR LF, e.g. "Authorization: Basic ...".
// false: no answer, *error says why.
bool Request(const std::string& host, int port, const std::string& method, const std::string& path,
             const std::vector<std::string>& headers, const std::string& body, int timeout_ms,
             Response* response, std::string* error);

// "Authorization: Basic <base64(user:password)>"
std::string BasicAuthorization(const std::string& user, const std::string& password);
std::string Base64(const std::string& data);

} // namespace http

#endif // HTTP_CLIENT_H
