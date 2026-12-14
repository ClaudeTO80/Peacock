/**
 * @file main.cpp
 * @brief Command-line dispatcher client: submits runs to the central node and inspects agents, over mutual TLS.
 * @details Usage:
 *          `peacock_dispatch --central HOST:PORT --token-file FILE --ca CA.pem --cert CERT.pem --key KEY.pem COMMAND`
 *          `peacock_dispatch --agent HOST:PORT --ca CA.pem --cert CERT.pem --key KEY.pem COMMAND`
 *
 *          Central commands (need --central and --token-file, the operator token):
 *          - `submit SUBMISSION TEMPLATE VERSION [--option K=V]... [--input ARG]...`  POST /runs, with the header
 *            `X-Submission-Id: SUBMISSION`. Repeating the same submission id returns the same run.
 *          - `status RUN`                          GET /runs/RUN
 *          - `cancel RUN`                          POST /runs/RUN/cancel
 *          - `agents`                              GET /agents: state and last capacity of each agent
 *          - `declare-dead AGENT --operator NAME --reason TEXT`  POST /agents/AGENT/declare-dead; the agent must
 *            be UNREACHABLE; its unfinished runs are retried or become INFRA
 *
 *          Agent commands (need --agent, for diagnosis only; they do not need the token):
 *          - `health`                              GET /health
 *          - `runs`                                GET /runs
 *
 *          The answer body goes to stdout. Exit status:
 *          - 0: the server answered with a 2xx status;
 *          - 1: the server answered with another status (its body is printed on stderr);
 *          - 2: invalid command line or unreadable token file;
 *          - 3: the server could not be reached, or the TLS handshake failed (certificate refused, untrusted CA).
 */
#include "Peacock/AgentClient.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitRejected = 1;
constexpr int kExitUsage = 2;
constexpr int kExitUnreachable = 3;

using Headers = std::vector<std::pair<std::string, std::string>>;
using Reply = std::expected<peacock::AgentReply, peacock::AgentError>;

/**
 * @brief Parsed command line.
 */
struct Command {
    bool central = false;                                         ///< --central was given instead of --agent.
    peacock::AgentEndpoint endpoint;                              ///< Server and certificates.
    std::string tokenPath;                                        ///< Operator token file (central only).
    std::string name;                                             ///< Command name.
    std::vector<std::string> positional;                          ///< Arguments of the command.
    std::vector<std::pair<std::string, std::string>> options;     ///< `--option K=V` of submit.
    std::vector<std::string> inputs;                              ///< `--input ARG` of submit.
    std::string reason;                                           ///< `--reason TEXT` of declare-dead.
    std::string operatorName;                                     ///< `--operator NAME` of declare-dead.
};

/**
 * @brief Prints the usage text.
 */
void printUsage(const char* program) {
    std::fprintf(stderr,
                 "usage: %s --central HOST:PORT --token-file FILE --ca CA.pem --cert CERT.pem --key KEY.pem\n"
                 "           submit SUBMISSION TEMPLATE VERSION [--option K=V]... [--input ARG]... | status RUN | "
                 "cancel RUN\n"
                 "   or: %s --agent HOST:PORT --ca CA.pem --cert CERT.pem --key KEY.pem health | runs\n",
                 program, program);
}

/**
 * @brief Parses HOST:PORT, splitting at the last colon.
 * @return The host and port, or std::nullopt if the port is not a number in 1..65535.
 */
std::optional<std::pair<std::string, int>> parseHostPort(const std::string& text) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
        return std::nullopt;
    }
    char* end = nullptr;
    const long port = std::strtol(text.c_str() + colon + 1, &end, 10);
    if (*end != '\0' || port < 1 || port > 65535) {
        return std::nullopt;
    }
    return std::make_pair(text.substr(0, colon), static_cast<int>(port));
}

/**
 * @brief Reads the command line.
 * @return The parsed command, or std::nullopt if the arguments are invalid.
 */
std::optional<Command> parseCommandLine(int argc, char** argv) {
    Command cmd;
    std::string server, ca, cert, key;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--agent" || arg == "--central" || arg == "--token-file" || arg == "--ca" || arg == "--cert" ||
            arg == "--key") {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            const std::string value = argv[++i];
            if (arg == "--agent" || arg == "--central") {
                if (!server.empty()) {
                    return std::nullopt;  // exactly one of --agent and --central
                }
                cmd.central = arg == "--central";
                server = value;
            } else if (arg == "--token-file") {
                cmd.tokenPath = value;
            } else if (arg == "--ca") {
                ca = value;
            } else if (arg == "--cert") {
                cert = value;
            } else {
                key = value;
            }
        } else {
            break;  // first non-option argument is the command
        }
    }
    if (i >= argc || server.empty() || ca.empty() || cert.empty() || key.empty()) {
        return std::nullopt;
    }
    if (cmd.central && cmd.tokenPath.empty()) {
        return std::nullopt;
    }
    const auto hostPort = parseHostPort(server);
    if (!hostPort) {
        return std::nullopt;
    }
    cmd.endpoint = {hostPort->first, hostPort->second, ca, cert, key};
    cmd.name = argv[i++];

    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (cmd.name == "declare-dead" && (arg == "--reason" || arg == "--operator")) {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            (arg == "--reason" ? cmd.reason : cmd.operatorName) = argv[++i];
        } else if (cmd.name == "submit" && (arg == "--option" || arg == "--input")) {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            const std::string value = argv[++i];
            if (arg == "--input") {
                cmd.inputs.push_back(value);
                continue;
            }
            const auto eq = value.find('=');
            if (eq == std::string::npos || eq == 0) {
                return std::nullopt;
            }
            cmd.options.emplace_back(value.substr(0, eq), value.substr(eq + 1));
        } else {
            cmd.positional.push_back(arg);
        }
    }
    return cmd;
}

/**
 * @brief Reads the operator token from a file, without surrounding whitespace.
 * @return The token, or std::nullopt if the file cannot be read or is empty.
 */
std::optional<std::string> readToken(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        return std::nullopt;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string token = buffer.str();
    while (!token.empty() && (token.back() == '\n' || token.back() == '\r' || token.back() == ' ')) {
        token.pop_back();
    }
    if (token.empty()) {
        return std::nullopt;
    }
    return token;
}

/**
 * @brief Builds the JSON body of a submission for a template, the form the central node expects.
 */
std::string submitBody(const Command& cmd, const std::string& templateName, const std::string& version) {
    // The central node reads options and inputArgs inside the template object, and rejects other members.
    std::string body = R"({"template":{"name":)" + peacock::jsonQuote(templateName) +
                       R"(,"version":)" + peacock::jsonQuote(version);
    if (!cmd.options.empty()) {
        body += R"(,"options":{)";
        for (std::size_t k = 0; k < cmd.options.size(); ++k) {
            if (k > 0) body += ",";
            body += peacock::jsonQuote(cmd.options[k].first) + ":" + peacock::jsonQuote(cmd.options[k].second);
        }
        body += "}";
    }
    if (!cmd.inputs.empty()) {
        body += R"(,"inputArgs":[)";
        for (std::size_t k = 0; k < cmd.inputs.size(); ++k) {
            if (k > 0) body += ",";
            body += peacock::jsonQuote(cmd.inputs[k]);
        }
        body += "]";
    }
    body += "}}";
    return body;
}

}  // namespace

/**
 * @brief Runs one command against the server.
 * @return The exit status described in the file comment.
 */
int main(int argc, char** argv) {
    const auto parsed = parseCommandLine(argc, argv);
    if (!parsed) {
        printUsage(argv[0]);
        return kExitUsage;
    }
    const Command& cmd = *parsed;
    const peacock::AgentClient client(cmd.endpoint);

    Headers auth;
    if (cmd.central) {
        const auto token = readToken(cmd.tokenPath);
        if (!token) {
            std::fprintf(stderr, "peacock_dispatch: cannot read the operator token in %s\n", cmd.tokenPath.c_str());
            return kExitUsage;
        }
        auth.emplace_back("Authorization", "Bearer " + *token);
    }

    Reply reply = std::unexpected(peacock::AgentError{});
    if (!cmd.central && cmd.name == "health" && cmd.positional.empty()) {
        reply = client.get("/health");
    } else if (!cmd.central && cmd.name == "runs" && cmd.positional.empty()) {
        reply = client.get("/runs");
    } else if (cmd.central && cmd.name == "submit" && cmd.positional.size() == 3) {
        Headers headers = auth;
        headers.emplace_back("X-Submission-Id", cmd.positional[0]);
        reply = client.post("/runs", submitBody(cmd, cmd.positional[1], cmd.positional[2]), headers);
    } else if (cmd.central && cmd.name == "status" && cmd.positional.size() == 1) {
        reply = client.get("/runs/" + cmd.positional[0], auth);
    } else if (cmd.central && cmd.name == "agents" && cmd.positional.empty()) {
        reply = client.get("/agents", auth);
    } else if (cmd.central && cmd.name == "declare-dead" && cmd.positional.size() == 1 && !cmd.reason.empty() &&
               !cmd.operatorName.empty()) {
        Headers headers = auth;
        headers.emplace_back("X-Operator", cmd.operatorName);
        reply = client.post("/agents/" + cmd.positional[0] + "/declare-dead",
                            R"({"reason":)" + peacock::jsonQuote(cmd.reason) + "}", headers);
    } else if (cmd.central && cmd.name == "cancel" && cmd.positional.size() == 1) {
        reply = client.post("/runs/" + cmd.positional[0] + "/cancel", "", auth);
    } else {
        printUsage(argv[0]);
        return kExitUsage;
    }

    if (!reply) {
        std::fprintf(stderr, "peacock_dispatch: %s\n", reply.error().message.c_str());
        return kExitUnreachable;
    }
    if (reply->status >= 200 && reply->status < 300) {
        std::printf("%s\n", reply->body.c_str());
        return kExitOk;
    }
    std::fprintf(stderr, "peacock_dispatch: server answered %d: %s\n", reply->status, reply->body.c_str());
    return kExitRejected;
}
