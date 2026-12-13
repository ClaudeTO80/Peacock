/**
 * @file Trust.cpp
 * @brief Implementation of the central trust record. See Trust.hpp.
 */
#include "Peacock/Trust.hpp"

#include "Peacock/EventJournal.hpp"

#include <TK4CPP/Crypto/Crypto.h>

#include <cstdint>
#include <functional>
#include <utility>

namespace peacock {

namespace {

namespace jwt = TK4CPP::JWT;
namespace db = TK4CPP::DB;
namespace crypto = TK4CPP::Crypto;

constexpr std::string_view kMetaMode = "revocation_mode";

/**
 * @brief Formats a database error for the caller.
 * @param what What was being done.
 * @param error The database error.
 * @return A message with the operation and the backend detail.
 */
std::string dbFailure(std::string_view what, const db::Error& error) {
    return std::string(what) + ": " + std::string(db::toString(error.code)) +
           (error.message.empty() ? std::string{} : " (" + error.message + ")");
}

/**
 * @brief Converts a time point to whole seconds since the epoch, for storage.
 */
std::int64_t toEpoch(std::chrono::system_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch()).count();
}

/**
 * @brief Converts stored seconds since the epoch back to a time point.
 */
std::chrono::system_clock::time_point fromEpoch(std::int64_t seconds) {
    return std::chrono::system_clock::time_point{std::chrono::seconds{seconds}};
}

/**
 * @brief Runs a list of statements inside one transaction.
 * @param conn Open connection.
 * @param body Statements to run between begin and commit; a failure rolls back.
 * @return Success, or the message of the first failure.
 */
std::expected<void, std::string> inTransaction(db::IConnection& conn,
                                               const std::function<std::expected<void, std::string>()>& body) {
    if (auto begun = conn.beginTransaction(); !begun) {
        return std::unexpected(dbFailure("begin transaction", begun.error()));
    }
    if (auto done = body(); !done) {
        (void)conn.rollback();
        return std::unexpected(done.error());
    }
    if (auto committed = conn.commit(); !committed) {
        (void)conn.rollback();
        return std::unexpected(dbFailure("commit", committed.error()));
    }
    return {};
}

}  // namespace

std::expected<RevocationMode, std::string> parseRevocationMode(std::string_view text) {
    if (text == "kid") return RevocationMode::Kid;
    if (text == "jti") return RevocationMode::Jti;
    return std::unexpected(std::string("revocation mode must be 'kid' or 'jti', got '") + std::string(text) + "'");
}

std::expected<std::unique_ptr<Trust>, std::string> Trust::open(const std::filesystem::path& dbFile,
                                                              RevocationMode mode,
                                                              std::chrono::system_clock::time_point now) {
    auto connected = db::connect({"sqlite3", "db=" + dbFile.string()});
    if (!connected) {
        return std::unexpected(dbFailure("open database", connected.error()));
    }
    std::unique_ptr<db::IConnection> conn = std::move(*connected);

    const char* schema[] = {
        "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS allowed_agents ("
        " agent_id TEXT PRIMARY KEY,"
        " enrolled_key TEXT NULL,"
        " revoked INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS revoked_tokens ("
        " jti TEXT PRIMARY KEY,"
        " expires_at INTEGER NOT NULL)",
    };
    for (const char* statement : schema) {
        if (auto r = conn->execute(statement); !r) {
            return std::unexpected(dbFailure("create table", r.error()));
        }
    }

    // The mode decides what a stored revocation means, so a record made in one mode is not opened in the other.
    const std::string modeText = mode == RevocationMode::Kid ? "kid" : "jti";
    auto stored = conn->query("SELECT value FROM meta WHERE key = :key", {{"key", std::string(kMetaMode)}});
    if (!stored) {
        return std::unexpected(dbFailure("read mode", stored.error()));
    }
    if (stored->rows.empty()) {
        if (auto r = conn->execute("INSERT INTO meta (key, value) VALUES (:key, :value)",
                                   {{"key", std::string(kMetaMode)}, {"value", modeText}});
            !r) {
            return std::unexpected(dbFailure("write mode", r.error()));
        }
    } else if (auto* text = std::get_if<std::string>(&stored->rows.front().front()); text == nullptr || *text != modeText) {
        return std::unexpected("database was created with revocation mode '" +
                               (text ? *text : std::string("?")) + "', refusing to open it as '" + modeText + "'");
    }

    jwt::VerifierOptions options{"peacock-agent", "peacock-central", std::chrono::seconds{30}};
    auto verifier = jwt::Verifier::create(options);
    if (!verifier) {
        return std::unexpected("create verifier: " + verifier.error().message);
    }
    auto revoked = std::make_shared<jwt::RevocationList>();
    verifier->setRevocationList(revoked);

    // Load the enrolled keys of agents that are not revoked.
    auto agents = conn->query("SELECT agent_id, enrolled_key, revoked FROM allowed_agents", {});
    if (!agents) {
        return std::unexpected(dbFailure("read agents", agents.error()));
    }
    for (const auto& row : agents->rows) {
        const auto* id = std::get_if<std::string>(&row[0]);
        const auto* pem = std::get_if<std::string>(&row[1]);
        const auto* isRevoked = std::get_if<std::int64_t>(&row[2]);
        if (id == nullptr || pem == nullptr || (isRevoked != nullptr && *isRevoked != 0)) continue;
        auto key = crypto::loadPublicKeyPem(*pem);
        if (!key) {
            return std::unexpected("stored key of agent '" + *id + "' is unreadable: " + key.error().message);
        }
        if (auto added = verifier->addKey(*id, std::move(*key), jwt::Algorithm::EdDSA); !added) {
            return std::unexpected("register key of agent '" + *id + "': " + added.error().message);
        }
    }

    // Load the revoked token identifiers that have not expired; drop the others.
    auto tokens = conn->query("SELECT jti, expires_at FROM revoked_tokens", {});
    if (!tokens) {
        return std::unexpected(dbFailure("read revoked tokens", tokens.error()));
    }
    for (const auto& row : tokens->rows) {
        const auto* jti = std::get_if<std::string>(&row[0]);
        const auto* expires = std::get_if<std::int64_t>(&row[1]);
        if (jti == nullptr || expires == nullptr) continue;
        if (fromEpoch(*expires) > now) {
            revoked->revoke(*jti, fromEpoch(*expires));
        }
    }
    if (auto r = conn->execute("DELETE FROM revoked_tokens WHERE expires_at <= :now", {{"now", toEpoch(now)}}); !r) {
        return std::unexpected(dbFailure("purge expired revocations", r.error()));
    }

    return std::unique_ptr<Trust>(new Trust(mode, std::move(conn), std::move(*verifier), std::move(revoked)));
}

Trust::Trust(RevocationMode mode, std::unique_ptr<db::IConnection> db, jwt::Verifier verifier,
             std::shared_ptr<jwt::RevocationList> revoked)
    : mode_(mode),
      db_(std::move(db)),
      verifier_(std::make_shared<jwt::Verifier>(std::move(verifier))),
      revoked_(std::move(revoked)) {}

Trust::~Trust() = default;

std::expected<void, std::string> Trust::allow(std::string_view agentId) {
    if (!isValidAgentId(agentId)) {
        return std::unexpected("invalid agent identifier");
    }
    std::lock_guard lock(dbMutex_);
    auto existing = db_->query("SELECT revoked FROM allowed_agents WHERE agent_id = :id", {{"id", std::string(agentId)}});
    if (!existing) {
        return std::unexpected(dbFailure("read agent", existing.error()));
    }
    if (!existing->rows.empty()) {
        const auto* revoked = std::get_if<std::int64_t>(&existing->rows.front().front());
        if (revoked != nullptr && *revoked != 0) {
            return std::unexpected("agent was revoked and cannot be allowed again");
        }
        return {};
    }
    if (auto r = db_->execute("INSERT INTO allowed_agents (agent_id) VALUES (:id)", {{"id", std::string(agentId)}}); !r) {
        return std::unexpected(dbFailure("allow agent", r.error()));
    }
    return {};
}

EnrollAnswer Trust::enroll(std::string_view agentId, std::string_view publicKeyPem, std::string_view proofToken,
                           std::chrono::system_clock::time_point now) {
    auto refuse = [](EnrollRefusal why, std::string message) {
        return EnrollAnswer{std::nullopt, why, std::move(message)};
    };

    auto key = crypto::loadPublicKeyPem(publicKeyPem);
    if (!key || key->type() != crypto::KeyType::Ed25519) {
        return refuse(EnrollRefusal::Invalid, "public key must be a PEM Ed25519 key");
    }

    // Proof of possession: the token must verify under the submitted key and name the agent.
    auto proofVerifier = jwt::Verifier::create(jwt::VerifierOptions{"peacock-agent", "peacock-central", std::chrono::seconds{30}});
    if (!proofVerifier) {
        return refuse(EnrollRefusal::Invalid, "create proof verifier: " + proofVerifier.error().message);
    }
    if (auto added = proofVerifier->addKey(std::string(agentId), *key, jwt::Algorithm::EdDSA); !added) {
        return refuse(EnrollRefusal::Invalid, "register submitted key: " + added.error().message);
    }
    auto proof = proofVerifier->verify(proofToken, now);
    if (!proof || proof->subject != agentId) {
        return refuse(EnrollRefusal::Invalid, "proof of possession of the key failed");
    }

    // Store the canonical form, so that the same key sent with other line endings still matches.
    auto canonicalPem = key->toPem();
    if (!canonicalPem) {
        return refuse(EnrollRefusal::Invalid, "cannot encode submitted key: " + canonicalPem.error().message);
    }
    const std::string canonical = *canonicalPem;

    std::lock_guard lock(dbMutex_);
    auto row = db_->query("SELECT enrolled_key, revoked FROM allowed_agents WHERE agent_id = :id",
                          {{"id", std::string(agentId)}});
    if (!row) {
        return refuse(EnrollRefusal::Invalid, dbFailure("read agent", row.error()));
    }
    if (row->rows.empty()) {
        return refuse(EnrollRefusal::NotAllowed, "agent is not allowed by the operator");
    }
    const auto& fields = row->rows.front();
    const auto* revoked = std::get_if<std::int64_t>(&fields[1]);
    if (revoked != nullptr && *revoked != 0) {
        return refuse(EnrollRefusal::Revoked, "agent was revoked");
    }
    if (const auto* pinned = std::get_if<std::string>(&fields[0]); pinned != nullptr) {
        if (*pinned == canonical) {
            return EnrollAnswer{EnrollOutcome::AlreadyEnrolled, std::nullopt, {}};
        }
        return refuse(EnrollRefusal::Conflict, "a different key is already enrolled for this agent");
    }

    // Store first, then register with the verifier. If the store fails nothing changes in memory. If the
    // registration fails after the commit, the agent is refused until a restart reloads the stored key.
    auto stored = inTransaction(*db_, [&]() -> std::expected<void, std::string> {
        auto r = db_->execute("UPDATE allowed_agents SET enrolled_key = :key WHERE agent_id = :id",
                              {{"key", canonical}, {"id", std::string(agentId)}});
        if (!r) return std::unexpected(dbFailure("store key", r.error()));
        return {};
    });
    if (!stored) {
        return refuse(EnrollRefusal::Invalid, stored.error());
    }
    auto added = verifier_->addKey(std::string(agentId), std::move(*key), jwt::Algorithm::EdDSA);
    if (!added) {
        return refuse(EnrollRefusal::Invalid, "register key: " + added.error().message);
    }
    return EnrollAnswer{EnrollOutcome::Created, std::nullopt, {}};
}

std::expected<void, std::string> Trust::revokeAgent(std::string_view agentId) {
    if (mode_ != RevocationMode::Kid) {
        return std::unexpected("agent revocation needs revocation mode 'kid'");
    }
    std::lock_guard lock(dbMutex_);
    auto row = db_->query("SELECT revoked FROM allowed_agents WHERE agent_id = :id", {{"id", std::string(agentId)}});
    if (!row) {
        return std::unexpected(dbFailure("read agent", row.error()));
    }
    if (row->rows.empty()) {
        return std::unexpected("unknown agent");
    }
    auto stored = inTransaction(*db_, [&]() -> std::expected<void, std::string> {
        auto r = db_->execute("UPDATE allowed_agents SET revoked = 1 WHERE agent_id = :id", {{"id", std::string(agentId)}});
        if (!r) return std::unexpected(dbFailure("revoke agent", r.error()));
        return {};
    });
    if (!stored) return stored;
    // Removed after the commit: a crash in between leaves the agent revoked in the record, and it is not
    // reloaded on restart.
    verifier_->removeKey(agentId);
    return {};
}

std::expected<void, std::string> Trust::revokeToken(std::string_view tokenId, std::chrono::system_clock::time_point expiresAt) {
    if (mode_ != RevocationMode::Jti) {
        return std::unexpected("token revocation needs revocation mode 'jti'");
    }
    if (tokenId.empty()) {
        return std::unexpected("token identifier is empty");
    }
    std::lock_guard lock(dbMutex_);
    auto r = db_->execute("INSERT OR REPLACE INTO revoked_tokens (jti, expires_at) VALUES (:jti, :exp)",
                          {{"jti", std::string(tokenId)}, {"exp", toEpoch(expiresAt)}});
    if (!r) {
        return std::unexpected(dbFailure("revoke token", r.error()));
    }
    revoked_->revoke(std::string(tokenId), expiresAt);
    return {};
}

std::expected<jwt::Claims, std::string> Trust::authenticate(std::string_view token, std::string_view agentId,
                                                           std::chrono::system_clock::time_point now) const {
    auto claims = verifier_->verify(token, now);
    if (!claims) {
        return std::unexpected(claims.error().message);
    }
    if (claims->subject != agentId) {
        return std::unexpected("token subject does not match the agent identifier");
    }
    return *claims;
}

}  // namespace peacock
