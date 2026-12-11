/**
 * @file AttemptSpec.cpp
 * @brief Implementation of serializeAttemptSpec() and parseAttemptSpec().
 */
#include "Peacock/AttemptSpec.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

namespace peacock {

namespace {

using TK4CPP::JSON::Value;

/**
 * @brief Reads a member that must be an integer.
 */
std::expected<std::int64_t, std::string> integerMember(const Value::Object& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->second.isInteger()) {
        return std::unexpected(std::string("attempt spec member '") + key + "' must be an integer");
    }
    const auto value = it->second.asInt64();
    if (!value) {
        return std::unexpected(std::string("attempt spec member '") + key + "' is out of range");
    }
    return *value;
}

/**
 * @brief Reads a member that must be a string.
 */
std::expected<std::string, std::string> stringMember(const Value::Object& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->second.isString()) {
        return std::unexpected(std::string("attempt spec member '") + key + "' must be a string");
    }
    const auto value = it->second.asString();
    if (!value) {
        return std::unexpected(std::string("attempt spec member '") + key + "' is not text");
    }
    return *value;
}

}  // namespace

std::string serializeAttemptSpec(const AttemptSpec& spec) {
    Value::Array args;
    for (const std::string& arg : spec.job.args) {
        args.emplace_back(arg);
    }
    Value::Object object;
    object.emplace("command", Value(spec.job.command));
    object.emplace("args", Value(std::move(args)));
    object.emplace("workdir", Value(spec.job.workdir));
    object.emplace("ramMb", Value(spec.job.ramMb));
    object.emplace("priority", Value(spec.job.priority));
    object.emplace("submittedAtMs", Value(spec.submittedAtMs));
    return TK4CPP::JSON::serialize(Value(std::move(object)));
}

std::expected<AttemptSpec, std::string> parseAttemptSpec(std::string_view text) {
    const auto parsed = TK4CPP::JSON::parse(text);
    if (!parsed) {
        return std::unexpected(std::string("attempt spec is not valid JSON"));
    }
    const auto root = parsed->asObject();
    if (!root) {
        return std::unexpected(std::string("attempt spec must be an object"));
    }
    const Value::Object& object = root->get();

    AttemptSpec spec;
    const auto command = stringMember(object, "command");
    const auto workdir = stringMember(object, "workdir");
    const auto ramMb = integerMember(object, "ramMb");
    const auto priority = integerMember(object, "priority");
    const auto submitted = integerMember(object, "submittedAtMs");
    if (!command || !workdir || !ramMb || !priority || !submitted) {
        const std::string* message = !command ? &command.error() : !workdir ? &workdir.error()
                                    : !ramMb ? &ramMb.error() : !priority ? &priority.error()
                                    : &submitted.error();
        return std::unexpected(*message);
    }
    const auto argsIt = object.find("args");
    if (argsIt == object.end() || !argsIt->second.isArray()) {
        return std::unexpected(std::string("attempt spec member 'args' must be an array"));
    }
    const auto argsArray = argsIt->second.asArray();
    if (!argsArray) {
        return std::unexpected(std::string("attempt spec member 'args' is malformed"));
    }
    for (const Value& arg : argsArray->get()) {
        const auto text = arg.asString();
        if (!text) {
            return std::unexpected(std::string("attempt spec arguments must be strings"));
        }
        spec.job.args.push_back(*text);
    }

    spec.job.command = *command;
    spec.job.workdir = *workdir;
    spec.job.ramMb = *ramMb;
    spec.job.priority = *priority;
    spec.submittedAtMs = *submitted;
    return spec;
}

}  // namespace peacock
