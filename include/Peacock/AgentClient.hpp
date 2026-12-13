/**
 * @file AgentClient.hpp
 * @brief Client the dispatcher uses to call a Peacock agent over mutual TLS.
 */
#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace peacock {

/**
 * @brief Where an agent listens and which certificates authenticate the two sides.
 */
struct AgentEndpoint {
    std::string host;      ///< Host name or address of the agent.
    int port = 0;          ///< TCP port of the agent.
    std::string caPath;    ///< PEM CA that signed the agent's server certificate.
    std::string certPath;  ///< PEM client certificate presented to the agent.
    std::string keyPath;   ///< PEM private key of the client certificate.
};

/**
 * @brief Answer of the agent: HTTP status and body.
 */
struct AgentReply {
    int status = 0;    ///< HTTP status code.
    std::string body;  ///< Response body, JSON.
};

/**
 * @brief The agent could not be reached or the TLS handshake failed.
 */
struct AgentError {
    std::string message;  ///< Human-readable reason.
};

/**
 * @brief Calls the agent's endpoints over TLS with a client certificate.
 * @details Every call opens a new connection. The server certificate is verified against caPath and the
 *          host name is checked. An agent that does not accept the client certificate closes the connection
 *          during the handshake, and the call returns an AgentError.
 */
class AgentClient {
public:
    /** @brief Builds a client for @p endpoint; no connection is opened yet. */
    explicit AgentClient(AgentEndpoint endpoint);

    /**
     * @brief Sends `GET path` with optional extra headers.
     * @param headers Name and value pairs added to the request, for example `Authorization`.
     */
    [[nodiscard]] std::expected<AgentReply, AgentError> get(
        std::string_view path,
        const std::vector<std::pair<std::string, std::string>>& headers = {}) const;

    /**
     * @brief Sends `POST path` with a JSON body and optional extra headers.
     * @param headers Name and value pairs added to the request, for example `Authorization`.
     */
    [[nodiscard]] std::expected<AgentReply, AgentError> post(
        std::string_view path, std::string_view body,
        const std::vector<std::pair<std::string, std::string>>& headers = {}) const;

private:
    AgentEndpoint endpoint_;
};

/**
 * @brief Quotes a text as a JSON string.
 * @details Escapes quotes, backslashes and control characters, so the result can be placed in a JSON body.
 */
std::string jsonQuote(std::string_view text);

}  // namespace peacock
