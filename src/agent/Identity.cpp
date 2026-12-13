/**
 * @file Identity.cpp
 * @brief Implementation of AgentIdentity: key file handling and token issue.
 */
#include "Peacock/Identity.hpp"

#include "Peacock/EventJournal.hpp"

#include <TK4CPP/Crypto/Crypto.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace peacock {

namespace {

constexpr const char* kKeyFileName = "agent.key";

/**
 * @brief Writes text to a new file readable and writable by the owner only.
 * @return An empty string on success, or the reason.
 */
std::string writeOwnerOnly(const std::filesystem::path& file, const std::string& text) {
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return "cannot create " + file.string() + ": " + std::strerror(errno);
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const std::string reason = std::strerror(errno);
            ::close(fd);
            return "cannot write " + file.string() + ": " + reason;
        }
        done += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0) {
        const std::string reason = std::strerror(errno);
        ::close(fd);
        return "cannot sync " + file.string() + ": " + reason;
    }
    ::close(fd);
    return {};
}

/**
 * @brief Quotes a text as a JSON string literal.
 */
std::string jsonString(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace

AgentIdentity::AgentIdentity(std::string agentId, std::string publicKeyPem, std::unique_ptr<TK4CPP::JWT::Signer> signer)
    : agentId_(std::move(agentId)), publicKeyPem_(std::move(publicKeyPem)), signer_(std::move(signer)) {}

AgentIdentity::AgentIdentity(AgentIdentity&&) noexcept = default;
AgentIdentity& AgentIdentity::operator=(AgentIdentity&&) noexcept = default;
AgentIdentity::~AgentIdentity() = default;

std::expected<AgentIdentity, std::string> AgentIdentity::loadOrCreate(const std::filesystem::path& directory,
                                                                      std::string agentId) {
    if (!isValidAgentId(agentId)) return std::unexpected("invalid agent id: '" + agentId + "'");

    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) return std::unexpected("cannot create identity directory " + directory.string() + ": " + ec.message());

    const auto keyFile = directory / kKeyFileName;
    std::string keyPem;
    if (std::filesystem::exists(keyFile, ec)) {
        std::ifstream in(keyFile);
        if (!in) return std::unexpected("cannot read " + keyFile.string());
        std::ostringstream text;
        text << in.rdbuf();
        keyPem = text.str();
    } else {
        auto generated = TK4CPP::Crypto::generatePrivateKey(TK4CPP::Crypto::KeyType::Ed25519);
        if (!generated) return std::unexpected("cannot generate agent key: " + generated.error().message);
        auto pem = generated->toPkcs8Pem();
        if (!pem) return std::unexpected("cannot encode agent key: " + pem.error().message);
        keyPem = *pem;
        if (const auto err = writeOwnerOnly(keyFile, keyPem); !err.empty()) return std::unexpected(err);
    }

    auto privateKey = TK4CPP::Crypto::loadPrivateKeyPem(keyPem);
    if (!privateKey) return std::unexpected("invalid key in " + keyFile.string() + ": " + privateKey.error().message);
    auto publicKey = privateKey->publicKey();
    if (!publicKey) return std::unexpected("cannot derive public key: " + publicKey.error().message);
    auto publicPem = publicKey->toPem();
    if (!publicPem) return std::unexpected("cannot encode public key: " + publicPem.error().message);

    auto signer = TK4CPP::JWT::Signer::create(std::string(kTokenIssuer));
    if (!signer) return std::unexpected("cannot create signer: " + signer.error().message);
    auto added = signer->addKey(agentId, std::move(*privateKey), TK4CPP::JWT::Algorithm::EdDSA);
    if (!added) return std::unexpected("cannot register agent key: " + added.error().message);

    return AgentIdentity(std::move(agentId), std::move(*publicPem),
                         std::make_unique<TK4CPP::JWT::Signer>(std::move(*signer)));
}

std::expected<std::string, std::string> AgentIdentity::issueToken(std::chrono::system_clock::time_point now) const {
    TK4CPP::JWT::Claims claims;
    claims.subject = agentId_;
    claims.audience = {std::string(kTokenAudience)};
    auto token = signer_->issue(claims, kTokenLifetime, now);
    if (!token) return std::unexpected("cannot issue token: " + token.error().message);
    return *token;
}

std::expected<void, std::string> enrollWithCentral(const AgentEndpoint& central, const AgentIdentity& identity,
                                                   std::chrono::seconds timeout, std::chrono::milliseconds retryEvery) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const AgentClient client(central);
    std::string lastProblem;
    while (true) {
        const auto proof = identity.issueToken(std::chrono::system_clock::now());
        if (!proof) return std::unexpected(proof.error());
        const std::string body = R"({"agentId":)" + jsonString(identity.agentId()) + R"(,"publicKeyPem":)" +
                                 jsonString(identity.publicKeyPem()) + R"(,"proof":)" + jsonString(*proof) + "}";
        const auto answer = client.post("/enroll", body);
        if (answer) {
            if (answer->status == 200 || answer->status == 201) return {};
            // 403: the operator has not allowed this agent yet. Anything else will not change by waiting.
            if (answer->status != 403) {
                return std::unexpected("dispatcher refused enrollment with status " + std::to_string(answer->status) +
                                       ": " + answer->body);
            }
            lastProblem = "the operator has not allowed agent '" + identity.agentId() + "' yet";
        } else {
            lastProblem = answer.error().message;
        }
        if (std::chrono::steady_clock::now() + retryEvery > deadline) {
            return std::unexpected("enrollment not completed: " + lastProblem);
        }
        std::this_thread::sleep_for(retryEvery);
    }
}

}  // namespace peacock
