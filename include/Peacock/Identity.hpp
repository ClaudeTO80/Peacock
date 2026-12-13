/**
 * @file Identity.hpp
 * @brief The agent's signing identity: its Ed25519 key, the tokens it issues, and the key it presents to the dispatcher.
 *
 * @details
 * Each agent owns one key pair. The private key never leaves the agent: it is stored in `agent.key` (PEM, mode
 * 0600) inside the identity directory. The public key is sent to the dispatcher when the agent enrolls. Every
 * request the agent makes carries a token signed with that key: the key id and the subject are the agent id, the
 * audience is kTokenAudience, and each token has its own identifier (`jti`).
 */
#pragma once

#include "Peacock/AgentClient.hpp"

#include <TK4CPP/JWT/Token.h>

#include <chrono>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace peacock {

/// Issuer written in every token an agent signs.
inline constexpr std::string_view kTokenIssuer = "peacock-agent";

/// Audience of every token an agent signs: the dispatcher.
inline constexpr std::string_view kTokenAudience = "peacock-central";

/// Lifetime of each token the agent issues.
inline constexpr std::chrono::seconds kTokenLifetime{300};

/**
 * @brief The key pair of one agent and the signer that uses it.
 */
class AgentIdentity {
public:
    /**
     * @brief Loads the key of an agent, or creates one when the directory has none.
     * @param directory Identity directory; created when missing. Holds `agent.key`.
     * @param agentId Identifier of the agent. Used as the key id of its tokens.
     * @return The identity, or an error message (unusable directory or key file, invalid agent id).
     * @note A new key is written with mode 0600; an existing key file is never overwritten.
     */
    static std::expected<AgentIdentity, std::string> loadOrCreate(const std::filesystem::path& directory,
                                                                  std::string agentId);

    AgentIdentity(AgentIdentity&&) noexcept;
    AgentIdentity& operator=(AgentIdentity&&) noexcept;
    ~AgentIdentity();

    /** @brief The public key in PEM, as sent to the dispatcher at enrollment. */
    [[nodiscard]] const std::string& publicKeyPem() const { return publicKeyPem_; }

    /** @brief The agent identifier. */
    [[nodiscard]] const std::string& agentId() const { return agentId_; }

    /**
     * @brief Issues a token for one request.
     * @param now Time of issue.
     * @return The compact token, or an error message.
     */
    [[nodiscard]] std::expected<std::string, std::string> issueToken(std::chrono::system_clock::time_point now) const;

private:
    AgentIdentity(std::string agentId, std::string publicKeyPem, std::unique_ptr<TK4CPP::JWT::Signer> signer);

    std::string agentId_;
    std::string publicKeyPem_;
    std::unique_ptr<TK4CPP::JWT::Signer> signer_;
};

/**
 * @brief Registers the agent's public key with the dispatcher.
 * @details Sends the key and a token signed with it as proof of possession. The dispatcher answers 403 until the
 *          operator has allowed this agent; the call retries every @p retryEvery until it succeeds, is refused for
 *          another reason, or @p timeout has passed.
 * @param central Address and certificates of the dispatcher.
 * @param identity The agent's identity.
 * @param timeout Longest time to keep trying.
 * @param retryEvery Pause between attempts.
 * @return Success once the dispatcher has the key, or an error message.
 */
std::expected<void, std::string> enrollWithCentral(const AgentEndpoint& central, const AgentIdentity& identity,
                                                   std::chrono::seconds timeout, std::chrono::milliseconds retryEvery);

}  // namespace peacock
