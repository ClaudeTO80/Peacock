/**
 * @file JobSpec.cpp
 * @brief Implementation of peacock::parseJobRequest().
 */
#include "Peacock/JobSpec.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <string>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <sstream>
#include <utility>

namespace peacock {
namespace {

/// Upper bound of a template ramMb (1 TiB); a larger value is a template error.
constexpr std::int64_t kMaxRamMb = 1024LL * 1024 * 1024;

using JsonObject = TK4CPP::JSON::Value::Object;
using JsonArray = TK4CPP::JSON::Value::Array;
using Values = std::map<std::string, std::string, std::less<>>;

/** @brief Builds a rejection with the given message. */
JobSpecError reject(std::string message) {
    return JobSpecError{std::move(message)};
}

/**
 * @brief Checks a template name or version.
 * @param name Candidate name.
 * @return true if it is 1 to 64 characters of letters, digits, `.`, `_` or `-`, not starting with `.`.
 */
bool isSafeName(std::string_view name) {
    if (name.empty() || name.size() > 64 || name.front() == '.') {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
               c == '_' || c == '-';
    });
}

/**
 * @brief Rejects members that are not in the allowed list.
 * @param object JSON object to check.
 * @param allowed Names of the members that may appear.
 * @param where Path of the object, for the error message.
 * @return Nothing if every member is allowed, otherwise the rejection.
 */
std::expected<void, JobSpecError> rejectUnknown(const JsonObject& object,
                                                std::initializer_list<std::string_view> allowed,
                                                std::string_view where) {
    for (const auto& [key, unused] : object) {
        (void)unused;
        if (std::find(allowed.begin(), allowed.end(), std::string_view(key)) == allowed.end()) {
            return std::unexpected(reject("unknown field " + std::string(where) + key));
        }
    }
    return {};
}

/**
 * @brief Reads an optional string member.
 * @return The value, or std::nullopt if the member is absent; a rejection if it is not a string.
 */
std::expected<std::optional<std::string>, JobSpecError> optionalString(const JsonObject& object,
                                                                       std::string_view key,
                                                                       std::string_view where) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return std::optional<std::string>{};
    }
    if (!it->second.isString()) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be a string"));
    }
    const auto value = it->second.asString();
    if (!value) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be a string"));
    }
    return std::optional<std::string>(*value);
}

/**
 * @brief Reads an optional array of strings; absent means empty.
 */
std::expected<std::vector<std::string>, JobSpecError> stringArray(const JsonObject& object, std::string_view key,
                                                                  std::string_view where) {
    std::vector<std::string> out;
    const auto it = object.find(key);
    if (it == object.end()) {
        return out;
    }
    if (!it->second.isArray()) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be an array of strings"));
    }
    const auto array = it->second.asArray();
    if (!array) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be an array of strings"));
    }
    for (const TK4CPP::JSON::Value& element : array->get()) {
        const auto text = element.isString() ? element.asString() : std::unexpected(TK4CPP::JSON::Error{});
        if (!text) {
            return std::unexpected(reject(std::string(where) + std::string(key) + " must be an array of strings"));
        }
        out.push_back(*text);
    }
    return out;
}

/**
 * @brief Reads an optional object whose members are all strings; absent means empty.
 */
std::expected<Values, JobSpecError> stringMap(const JsonObject& object, std::string_view key,
                                              std::string_view where) {
    Values out;
    const auto it = object.find(key);
    if (it == object.end()) {
        return out;
    }
    if (!it->second.isObject()) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be an object of strings"));
    }
    const auto members = it->second.asObject();
    if (!members) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be an object of strings"));
    }
    for (const auto& [name, value] : members->get()) {
        const auto text = value.isString() ? value.asString() : std::unexpected(TK4CPP::JSON::Error{});
        if (!text) {
            return std::unexpected(reject(std::string(where) + std::string(key) + "." + name + " must be a string"));
        }
        out[name] = *text;
    }
    return out;
}

/**
 * @brief Replaces each `{key}` in @p text with its value; `{{` and `}}` stand for a literal `{` and `}`.
 * @details The doubled form is checked before the placeholder form, as in printf-style format strings.
 *          Values are appended as they are and are never scanned again, so a value may contain braces.
 * @return The substituted text, or a rejection for an unmatched brace or an undeclared key.
 */
std::expected<std::string, JobSpecError> substitute(std::string_view text, const Values& values) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        const bool doubled = i + 1 < text.size() && text[i + 1] == c;
        if (c == '}' && doubled) {
            out.push_back('}');
            i += 2;
            continue;
        }
        if (c == '}') {
            return std::unexpected(reject("unmatched '}' in template"));
        }
        if (c == '{' && doubled) {
            out.push_back('{');
            i += 2;
            continue;
        }
        if (c != '{') {
            out.push_back(c);
            ++i;
            continue;
        }
        const auto close = text.find('}', i + 1);
        if (close == std::string_view::npos) {
            return std::unexpected(reject("unclosed '{' in template"));
        }
        const std::string key(text.substr(i + 1, close - i - 1));
        const auto it = values.find(key);
        if (it == values.end()) {
            return std::unexpected(reject("undeclared placeholder {" + key + "} in template"));
        }
        out += it->second;
        i = close + 1;
    }
    return out;
}

/**
 * @brief Reads an optional boolean member; absent means false.
 */
std::expected<bool, JobSpecError> optionalBool(const JsonObject& object, std::string_view key,
                                               std::string_view where) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return false;
    }
    const auto value = it->second.isBool() ? it->second.asBool() : std::unexpected(TK4CPP::JSON::Error{});
    if (!value) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be true or false"));
    }
    return *value;
}

/**
 * @brief Reads an integer member, returning @p fallback when it is absent.
 * @details Only integers are accepted; a real number or a string is rejected.
 */
std::expected<std::int64_t, JobSpecError> optionalInteger(const JsonObject& object, std::string_view key,
                                                          std::int64_t fallback, std::string_view where) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return fallback;
    }
    const auto value = it->second.isInteger() ? it->second.asInt64() : std::unexpected(TK4CPP::JSON::Error{});
    if (!value) {
        return std::unexpected(reject(std::string(where) + std::string(key) + " must be an integer"));
    }
    return *value;
}

/**
 * @brief Checks an option value or an input argument before it reaches the command line.
 * @details A value may not start with `-`, so it cannot be read as a flag of the program, and may not
 *          contain NUL. Arguments are passed to the program as argv, never through a shell.
 */
std::expected<void, JobSpecError> checkValue(std::string_view value, std::string_view what) {
    if (!value.empty() && value.front() == '-') {
        return std::unexpected(reject(std::string(what) + " may not start with '-'"));
    }
    if (value.find('\0') != std::string_view::npos) {
        return std::unexpected(reject(std::string(what) + " may not contain NUL"));
    }
    return {};
}

/**
 * @brief Expands a template request into a concrete job.
 * @param request The `template` object of the request.
 * @param templatesDir Root directory of the templates.
 */
std::expected<JobSpec, JobSpecError> expandTemplate(const JsonObject& request,
                                                    const std::filesystem::path& templatesDir) {
    const auto name = optionalString(request, "name", "template.");
    const auto version = optionalString(request, "version", "template.");
    if (!name || !version) {
        return std::unexpected(name ? version.error() : name.error());
    }
    if (!name->has_value() || !version->has_value()) {
        return std::unexpected(reject("template requires 'name' and 'version'"));
    }
    if (!isSafeName(**name) || !isSafeName(**version)) {
        return std::unexpected(reject("invalid template name or version"));
    }
    if (auto ok = rejectUnknown(request, {"name", "version", "options", "inputArgs"}, "template."); !ok) {
        return std::unexpected(ok.error());
    }

    const std::filesystem::path file = templatesDir / **name / (**version + ".json");
    std::ifstream stream(file);
    if (!stream) {
        return std::unexpected(reject("template not found: " + **name + " " + **version));
    }
    std::stringstream buffer;
    buffer << stream.rdbuf();

    auto parsed = TK4CPP::JSON::parse(buffer.str());
    if (!parsed) {
        return std::unexpected(reject("template " + **name + " " + **version + " is not valid JSON"));
    }
    const auto templateRef = parsed->asObject();
    if (!templateRef) {
        return std::unexpected(reject("template " + **name + " " + **version + " must be an object"));
    }
    const JsonObject& definition = templateRef->get();

    if (auto ok = rejectUnknown(definition, {"command", "args", "workdir", "options", "allowInputArgs", "ramMb", "priority", "requirements"},
                                "template file ");
        !ok) {
        return std::unexpected(ok.error());
    }
    const auto allowInputArgs = optionalBool(definition, "allowInputArgs", "template file ");
    if (!allowInputArgs) {
        return std::unexpected(allowInputArgs.error());
    }
    // ramMb is the memory the job is expected to need; the scheduler admits it only when that much is free.
    // priority is added to the score of the queued job, see Scheduler.hpp.
    const auto ramMb = optionalInteger(definition, "ramMb", 0, "template file ");
    const auto priority = optionalInteger(definition, "priority", 0, "template file ");
    if (!ramMb || !priority) {
        return std::unexpected(!ramMb ? ramMb.error() : priority.error());
    }
    if (*ramMb <= 0 || *ramMb > kMaxRamMb) {
        return std::unexpected(reject("template " + **name + " " + **version + " needs a ramMb between 1 and " +
                                      std::to_string(kMaxRamMb)));
    }
    if (*priority < -1000 || *priority > 1000) {
        return std::unexpected(reject("template " + **name + " " + **version + " priority must be between -1000 and 1000"));
    }
    const auto command = optionalString(definition, "command", "template file ");
    if (!command) {
        return std::unexpected(command.error());
    }
    if (!command->has_value() || (*command)->empty()) {
        return std::unexpected(reject("template " + **name + " " + **version + " has no command"));
    }
    const auto args = stringArray(definition, "args", "template file ");
    const auto workdir = optionalString(definition, "workdir", "template file ");
    const auto defaults = stringMap(definition, "options", "template file ");
    if (!args || !workdir || !defaults) {
        return std::unexpected(!args ? args.error() : !workdir ? workdir.error() : defaults.error());
    }

    Values values = *defaults;
    const auto overrides = stringMap(request, "options", "template.");
    if (!overrides) {
        return std::unexpected(overrides.error());
    }
    for (const auto& [key, value] : *overrides) {
        if (values.find(key) == values.end()) {
            return std::unexpected(reject("unknown option '" + key + "' for template " + **name + " " + **version));
        }
        if (auto ok = checkValue(value, "option '" + key + "'"); !ok) {
            return std::unexpected(ok.error());
        }
        values[key] = value;
    }

    // Placeholders are allowed in the arguments only. A request must never choose the program or
    // the working directory, so a placeholder there is rejected when the template is read.
    if ((*command)->find_first_of("{}") != std::string::npos ||
        (workdir->has_value() && (*workdir)->find_first_of("{}") != std::string::npos)) {
        return std::unexpected(reject("template " + **name + " " + **version +
                                      ": placeholders are allowed only in args"));
    }

    JobSpec spec;
    spec.ramMb = *ramMb;
    spec.priority = *priority;
    // requirements tells the dispatcher where the job may run. Optional; the agent never receives it.
    if (auto found = definition.find("requirements"); found != definition.end()) {
        const auto requirementsRef = found->second.asObject();
        if (!requirementsRef) {
            return std::unexpected(reject("template " + **name + " " + **version + " requirements must be an object"));
        }
        const JsonObject& requirements = requirementsRef->get();
        if (auto ok = rejectUnknown(requirements, {"os", "tags"}, "template file requirements "); !ok) {
            return std::unexpected(ok.error());
        }
        const auto os = optionalString(requirements, "os", "template file requirements ");
        const auto tags = stringArray(requirements, "tags", "template file requirements ");
        if (!os || !tags) {
            return std::unexpected(!os ? os.error() : tags.error());
        }
        spec.requiredOs = os->value_or("");
        for (const std::string& tag : *tags) {
            if (tag.empty() || tag.find('\n') != std::string::npos) {
                return std::unexpected(reject("template " + **name + " " + **version + " requirements.tags must not be empty or contain newlines"));
            }
        }
        spec.requiredTags = *tags;
    }
    spec.command = **command;
    for (const std::string& arg : *args) {
        const auto expanded = substitute(arg, values);
        if (!expanded) {
            return std::unexpected(expanded.error());
        }
        spec.args.push_back(*expanded);
    }
    if (workdir->has_value()) {
        const auto expanded = substitute(**workdir, values);
        if (!expanded) {
            return std::unexpected(expanded.error());
        }
        spec.workdir = *expanded;
    }

    const auto inputArgs = stringArray(request, "inputArgs", "template.");
    if (!inputArgs) {
        return std::unexpected(inputArgs.error());
    }
    if (!inputArgs->empty() && !*allowInputArgs) {
        return std::unexpected(reject("template " + **name + " " + **version + " does not accept inputArgs"));
    }
    for (const std::string& input : *inputArgs) {
        if (auto ok = checkValue(input, "inputArgs element"); !ok) {
            return std::unexpected(ok.error());
        }
    }
    spec.args.insert(spec.args.end(), inputArgs->begin(), inputArgs->end());

    if (spec.command.empty()) {
        return std::unexpected(reject("template " + **name + " " + **version + " expands to an empty command"));
    }
    if (!spec.workdir.empty() && !std::filesystem::path(spec.workdir).is_absolute()) {
        return std::unexpected(reject("workdir must be absolute"));
    }
    return spec;
}

}  // namespace

std::expected<JobSpec, JobSpecError> parseJobRequest(std::string_view body, const std::filesystem::path& templatesDir) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected(reject("body is not valid JSON"));
    }
    const auto objectRef = root->asObject();
    if (!objectRef) {
        return std::unexpected(reject("body must be a JSON object"));
    }
    const JsonObject& object = objectRef->get();

    // Only templates are accepted. A request cannot name a program, an argument list or a working
    // directory: every command comes from a template file that the operator placed on this machine.
    const auto templateIt = object.find("template");
    if (templateIt == object.end()) {
        return std::unexpected(reject("request must contain a 'template' object; direct commands are not accepted"));
    }
    if (auto ok = rejectUnknown(object, {"template"}, ""); !ok) {
        return std::unexpected(ok.error());
    }
    if (!templateIt->second.isObject()) {
        return std::unexpected(reject("'template' must be an object"));
    }
    const auto templateRef = templateIt->second.asObject();
    if (!templateRef) {
        return std::unexpected(reject("'template' must be an object"));
    }
    return expandTemplate(templateRef->get(), templatesDir);
}

std::expected<JobSpec, JobSpecError> parseDispatchSpec(std::string_view body) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected(reject("body is not valid JSON"));
    }
    const auto objectRef = root->asObject();
    if (!objectRef) {
        return std::unexpected(reject("body must be a JSON object"));
    }
    const JsonObject& object = objectRef->get();
    if (auto known = rejectUnknown(object, {"command", "args", "workdir", "ramMb", "priority"}, ""); !known) {
        return std::unexpected(known.error());
    }

    JobSpec job;
    const auto command = optionalString(object, "command", "");
    if (!command) return std::unexpected(command.error());
    if (!command->has_value() || (*command)->empty() || (*command)->find('\0') != std::string::npos) {
        return std::unexpected(reject("command is required and must be a non-empty string without NUL"));
    }
    job.command = **command;

    auto args = stringArray(object, "args", "");
    if (!args) return std::unexpected(args.error());
    for (const std::string& arg : *args) {
        if (arg.find('\0') != std::string::npos) {
            return std::unexpected(reject("args may not contain NUL"));
        }
    }
    job.args = std::move(*args);

    const auto workdir = optionalString(object, "workdir", "");
    if (!workdir) return std::unexpected(workdir.error());
    if (workdir->has_value()) {
        if (!(*workdir)->empty() && !std::filesystem::path(**workdir).is_absolute()) {
            return std::unexpected(reject("workdir must be absolute"));
        }
        job.workdir = **workdir;
    }

    const auto ram = object.find("ramMb");
    if (ram == object.end()) {
        return std::unexpected(reject("ramMb is required"));
    }
    const auto ramValue = ram->second.asInt64();
    if (!ramValue || *ramValue < 1 || *ramValue > kMaxRamMb) {
        return std::unexpected(reject("ramMb must be an integer from 1 to 1 TiB"));
    }
    job.ramMb = *ramValue;

    if (const auto prio = object.find("priority"); prio != object.end()) {
        const auto value = prio->second.asInt64();
        if (!value || *value < -1000 || *value > 1000) {
            return std::unexpected(reject("priority must be an integer from -1000 to 1000"));
        }
        job.priority = *value;
    }
    return job;
}

namespace {

/// Quotes a text as a JSON string: quotes, backslashes and control characters are escaped.
std::string quoteText(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out + "\"";
}

}  // namespace

std::string serializeDispatchSpec(const JobSpec& job) {
    std::string out = R"({"command":)" + quoteText(job.command) + R"(,"args":[)";
    for (std::size_t i = 0; i < job.args.size(); ++i) {
        if (i > 0) out += ',';
        out += quoteText(job.args[i]);
    }
    out += "]";
    if (!job.workdir.empty()) {
        out += R"(,"workdir":)" + quoteText(job.workdir);
    }
    out += R"(,"ramMb":)" + std::to_string(job.ramMb) + R"(,"priority":)" + std::to_string(job.priority) + "}";
    return out;
}

}  // namespace peacock

