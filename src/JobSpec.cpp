/**
 * @file JobSpec.cpp
 * @brief Implementation of peacock::parseJobRequest().
 */
#include "Peacock/JobSpec.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <sstream>
#include <utility>

namespace peacock {
namespace {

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
 * @brief Replaces each `{key}` in @p text with its value.
 * @return The substituted text, or a rejection for an unmatched brace or an undeclared key.
 */
std::expected<std::string, JobSpecError> substitute(std::string_view text, const Values& values) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '}') {
            return std::unexpected(reject("unmatched '}' in template"));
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

    if (auto ok = rejectUnknown(definition, {"command", "args", "workdir", "options"}, "template file ");
        !ok) {
        return std::unexpected(ok.error());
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
        values[key] = value;
    }

    JobSpec spec;
    const auto expandedCommand = substitute(**command, values);
    if (!expandedCommand) {
        return std::unexpected(expandedCommand.error());
    }
    spec.command = *expandedCommand;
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
    spec.args.insert(spec.args.end(), inputArgs->begin(), inputArgs->end());

    if (spec.command.empty()) {
        return std::unexpected(reject("template " + **name + " " + **version + " expands to an empty command"));
    }
    if (!spec.workdir.empty() && !std::filesystem::path(spec.workdir).is_absolute()) {
        return std::unexpected(reject("workdir must be absolute"));
    }
    return spec;
}

/**
 * @brief Reads a direct request: command, args and workdir.
 */
std::expected<JobSpec, JobSpecError> directSpec(const JsonObject& root) {
    if (auto ok = rejectUnknown(root, {"command", "args", "workdir"}, ""); !ok) {
        return std::unexpected(ok.error());
    }
    const auto command = optionalString(root, "command", "");
    if (!command) {
        return std::unexpected(command.error());
    }
    if (!command->has_value() || (*command)->empty()) {
        return std::unexpected(reject("'command' must be a non-empty string"));
    }
    const auto args = stringArray(root, "args", "");
    const auto workdir = optionalString(root, "workdir", "");
    if (!args || !workdir) {
        return std::unexpected(!args ? args.error() : workdir.error());
    }

    JobSpec spec;
    spec.command = **command;
    spec.args = *args;
    if (workdir->has_value()) {
        spec.workdir = **workdir;
        if (!std::filesystem::path(spec.workdir).is_absolute()) {
            return std::unexpected(reject("workdir must be absolute"));
        }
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

    if (object.find("template") != object.end()) {
        if (auto ok = rejectUnknown(object, {"template"}, ""); !ok) {
            return std::unexpected(ok.error());
        }
        const auto& templateValue = object.find("template")->second;
        if (!templateValue.isObject()) {
            return std::unexpected(reject("'template' must be an object"));
        }
        const auto templateRef = templateValue.asObject();
        if (!templateRef) {
            return std::unexpected(reject("'template' must be an object"));
        }
        return expandTemplate(templateRef->get(), templatesDir);
    }
    return directSpec(object);
}

}  // namespace peacock
