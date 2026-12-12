/**
 * @file main.cpp
 * @brief Command-line dispatcher client: calls one Peacock agent over mutual TLS.
 * @details Usage:
 *          `peacock_dispatch --agent HOST:PORT --ca CA.pem --cert CERT.pem --key KEY.pem COMMAND [ARGS]`
 *
 *          Commands:
 *          - `health`                              GET /health
 *          - `runs`                                GET /runs
 *          - `start ATTEMPT TEMPLATE VERSION [--option K=V]... [--input ARG]...`  POST /runs/ATTEMPT/start
 *          - `cancel ATTEMPT`                      POST /runs/ATTEMPT/cancel
 *
 *          The answer body goes to stdout. Exit status:
 *          - 0: the agent answered with a 2xx status;
 *          - 1: the agent answered with another status (its body is printed on stderr);
 *          - 2: invalid command line;
 *          - 3: the agent could not be reached, or the TLS handshake failed (certificate refused, untrusted CA).
 */
#include "Peacock/AgentClient.hpp"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitRejected = 1;
constexpr int kExitUsage = 2;
constexpr int kExitUnreachable = 3;

/**
 * @brief Parsed command line.
 */
struct Command {
    peacock::AgentEndpoint endpoint;                              ///< Agent and certificates.
    std::string name;                                             ///< health, runs, start or cancel.
    std::vector<std::string> positional;                          ///< Arguments of the command.
    std::vector<std::pair<std::string, std::string>> options;     ///< `--option K=V` of start.
    std::vector<std::string> inputs;                              ///< `--input ARG` of start.
};

/**
 * @brief Prints the usage text.
 */
void printUsage(const char* program) {
    std::fprintf(stderr,
                 "usage: %s --agent HOST:PORT --ca CA.pem --cert CERT.pem --key KEY.pem COMMAND [ARGS]\n"
                 "commands: health | runs | start ATTEMPT TEMPLATE VERSION [--option K=V]... [--input ARG]... "
                 "| cancel ATTEMPT\n",
                 program);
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
    std::string agent, ca, cert, key;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--agent" || arg == "--ca" || arg == "--cert" || arg == "--key") {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            const std::string value = argv[++i];
            if (arg == "--agent") agent = value;
            else if (arg == "--ca") ca = value;
            else if (arg == "--cert") cert = value;
            else key = value;
        } else {
            break;  // first non-option argument is the command
        }
    }
    if (i >= argc || agent.empty() || ca.empty() || cert.empty() || key.empty()) {
        return std::nullopt;
    }
    const auto hostPort = parseHostPort(agent);
    if (!hostPort) {
        return std::nullopt;
    }
    cmd.endpoint = {hostPort->first, hostPort->second, ca, cert, key};
    cmd.name = argv[i++];

    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (cmd.name == "start" && (arg == "--option" || arg == "--input")) {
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
 * @brief Builds the JSON body of a start request for a template.
 */
std::string startBody(const Command& cmd, const std::string& templateName, const std::string& version) {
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
 * @brief Runs one command against the agent.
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

    std::expected<peacock::AgentReply, peacock::AgentError> reply = std::unexpected(peacock::AgentError{});
    if (cmd.name == "health" && cmd.positional.empty()) {
        reply = client.get("/health");
    } else if (cmd.name == "runs" && cmd.positional.empty()) {
        reply = client.get("/runs");
    } else if (cmd.name == "start" && cmd.positional.size() == 3) {
        const std::string path = "/runs/" + cmd.positional[0] + "/start";
        reply = client.post(path, startBody(cmd, cmd.positional[1], cmd.positional[2]));
    } else if (cmd.name == "cancel" && cmd.positional.size() == 1) {
        reply = client.post("/runs/" + cmd.positional[0] + "/cancel", "");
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
    std::fprintf(stderr, "peacock_dispatch: agent answered %d: %s\n", reply->status, reply->body.c_str());
    return kExitRejected;
}
