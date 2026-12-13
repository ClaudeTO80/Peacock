/**
 * @file AgentClient.cpp
 * @brief Implementation of peacock::AgentClient and peacock::jsonQuote().
 */
#include "Peacock/AgentClient.hpp"

#include <httplib.h>

#include <chrono>
#include <cstdio>
#include <utility>

namespace peacock {

namespace {

/// Time allowed to open the connection and complete the TLS handshake.
constexpr std::chrono::seconds kConnectTimeout{5};

/// Time allowed for the agent's answer once the request is sent.
constexpr std::chrono::seconds kReadTimeout{10};

/**
 * @brief Opens a TLS connection with the client certificate and performs one request on it.
 * @param endpoint Agent to reach and the certificates to use.
 * @param request Callable taking the client and returning an httplib::Result.
 * @return The agent's status and body, or the reason the call failed.
 */
template <typename Request>
std::expected<AgentReply, AgentError> perform(const AgentEndpoint& endpoint, Request request) {
    httplib::SSLClient client(endpoint.host, endpoint.port, endpoint.certPath, endpoint.keyPath);
    if (!client.is_valid()) {
        return std::unexpected(AgentError{"cannot load client certificate " + endpoint.certPath +
                                          " or key " + endpoint.keyPath});
    }
    client.set_ca_cert_path(endpoint.caPath);
    client.enable_server_certificate_verification(true);
    client.enable_server_hostname_verification(true);
    client.set_connection_timeout(kConnectTimeout);
    client.set_read_timeout(kReadTimeout);

    httplib::Result result = request(client);
    if (!result) {
        // A refused client certificate also ends here: the agent closes the connection during the handshake.
        return std::unexpected(AgentError{"no answer from " + endpoint.host + ":" +
                                          std::to_string(endpoint.port) + " (" +
                                          httplib::to_string(result.error()) + ")"});
    }
    return AgentReply{result->status, result->body};
}

}  // namespace

AgentClient::AgentClient(AgentEndpoint endpoint) : endpoint_(std::move(endpoint)) {}

std::expected<AgentReply, AgentError> AgentClient::get(
    std::string_view path, const std::vector<std::pair<std::string, std::string>>& headers) const {
    const std::string target(path);
    httplib::Headers extra;
    for (const auto& [name, value] : headers) extra.emplace(name, value);
    return perform(endpoint_, [&](httplib::SSLClient& client) { return client.Get(target, extra); });
}

std::expected<AgentReply, AgentError> AgentClient::post(
    std::string_view path, std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& headers) const {
    const std::string target(path);
    const std::string payload(body);
    httplib::Headers extra;
    for (const auto& [name, value] : headers) extra.emplace(name, value);
    return perform(endpoint_, [&](httplib::SSLClient& client) {
        return client.Post(target, extra, payload, "application/json");
    });
}

std::string jsonQuote(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(c));
                    out += buffer;
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace peacock
