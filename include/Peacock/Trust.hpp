/**
 * @file Trust.hpp
 * @brief The dispatcher's record of which agents may connect, their public keys, and what is revoked.
 *
 * @details
 * The record lives in a database (TK4CPP::DB, SQLite), so it survives restarts. It holds:
 * - the allowlist of agent identifiers, set by the operator (`allow`);
 * - each enrolled agent's public key, pinned at first enrollment (`enroll`);
 * - the revocations of the chosen mode: in `kid` mode an agent is revoked and its key removed from the
 *   verifier; in `jti` mode single tokens are revoked by their identifier until they would have expired.
 *
 * Every request that carries an agent token is checked with `authenticate`, which uses the same verifier in
 * both modes. The mode only decides what a revocation means and which field the operator supplies.
 */
#pragma once

#include <TK4CPP/JWT/Token.h>

#include <TK4CPP/DB/DB.h>

#include <chrono>
#include <optional>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace peacock {

/**
 * @brief What a revocation removes.
 */
enum class RevocationMode {
    Kid,  ///< An agent's key is removed: all its tokens stop working, and it cannot enroll again.
    Jti,  ///< Single tokens are refused by identifier until they expire.
};

/**
 * @brief Parses the value of `--revocation`.
 * @return The mode, or an error for any value other than `kid` or `jti`.
 */
std::expected<RevocationMode, std::string> parseRevocationMode(std::string_view text);

/**
 * @brief Outcome of an enrollment that was accepted.
 */
enum class EnrollOutcome {
    Created,          ///< The key was pinned now.
    AlreadyEnrolled,  ///< The same key was already pinned; nothing changed.
};

/**
 * @brief Reason an enrollment was refused.
 */
enum class EnrollRefusal {
    Invalid,      ///< The public key is not a usable Ed25519 key.
    NotAllowed,   ///< The operator has not allowed this agent identifier.
    Revoked,      ///< The agent was revoked.
    Conflict,     ///< A different key is already pinned for this identifier.
};

/**
 * @brief Enrollment answer: either an outcome or a refusal, with a message for the refusal.
 */
struct EnrollAnswer {
    std::optional<EnrollOutcome> outcome;  ///< Set when accepted.
    std::optional<EnrollRefusal> refusal;  ///< Set when refused.
    std::string message;                   ///< Human-readable reason.
};

/**
 * @brief Database-backed record of agents, keys and revocations, plus the token verifier that uses it.
 * @details All database calls are serialised with an internal mutex; the verifier is thread-safe by itself.
 */
class Trust {
public:
    /**
     * @brief Opens (and creates, if needed) the record in an SQLite file.
     * @param dbFile SQLite database file.
     * @param mode Revocation mode, fixed for the life of the record.
     * @param now Current time, used to drop expired revocations.
     * @return The record, or an error message.
     */
    static std::expected<std::unique_ptr<Trust>, std::string> open(const std::filesystem::path& dbFile,
                                                                  RevocationMode mode,
                                                                  std::chrono::system_clock::time_point now);

    Trust(const Trust&) = delete;
    Trust& operator=(const Trust&) = delete;
    ~Trust();

    /** @brief The revocation mode of this record. */
    [[nodiscard]] RevocationMode mode() const noexcept { return mode_; }

    /**
     * @brief Allows an agent identifier to enroll. Idempotent.
     * @return Success, or an error (invalid identifier, agent already revoked, database failure).
     */
    std::expected<void, std::string> allow(std::string_view agentId);

    /**
     * @brief Pins the public key of an allowed agent.
     * @details The caller must prove it holds the private key: @p proofToken is a token signed with that key,
     *          with subject @p agentId. Without this, anyone who could reach the endpoint could pin a key for
     *          an allowed identifier first.
     * @param agentId Identifier that was allowed.
     * @param publicKeyPem Public key of the agent, PEM.
     * @param proofToken Compact token signed by the private key of @p publicKeyPem.
     * @param now Time of the check.
     * @return The outcome, or a refusal with the reason. Database failures are returned as a refusal of kind Invalid.
     */
    EnrollAnswer enroll(std::string_view agentId, std::string_view publicKeyPem, std::string_view proofToken,
                        std::chrono::system_clock::time_point now);

    /**
     * @brief Revokes an agent (kid mode only): its key is removed and it cannot enroll again.
     * @return Success, `NotFound` as an error message when the identifier is unknown, or an error for the wrong mode.
     */
    std::expected<void, std::string> revokeAgent(std::string_view agentId);

    /**
     * @brief Revokes one token identifier until @p expiresAt (jti mode only).
     * @return Success, or an error for the wrong mode, an empty identifier, or a database failure.
     */
    std::expected<void, std::string> revokeToken(std::string_view tokenId, std::chrono::system_clock::time_point expiresAt);

    /**
     * @brief Checks a token presented by an agent.
     * @param token Compact token from the `Authorization: Bearer` header.
     * @param agentId Agent the request claims to come from; must equal the token subject.
     * @param now Time of the check.
     * @return The claims, or a message explaining the refusal.
     */
    std::expected<TK4CPP::JWT::Claims, std::string> authenticate(std::string_view token, std::string_view agentId,
                                                               std::chrono::system_clock::time_point now) const;

private:
    Trust(RevocationMode mode, std::unique_ptr<TK4CPP::DB::IConnection> db,
          TK4CPP::JWT::Verifier verifier, std::shared_ptr<TK4CPP::JWT::RevocationList> revoked);

    RevocationMode mode_;
    std::unique_ptr<TK4CPP::DB::IConnection> db_;
    std::shared_ptr<TK4CPP::JWT::Verifier> verifier_;
    std::shared_ptr<TK4CPP::JWT::RevocationList> revoked_;
    std::mutex dbMutex_;
};

}  // namespace peacock
