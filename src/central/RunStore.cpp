/**
 * @file RunStore.cpp
 * @brief Implementation of peacock::RunStore: runs and attempts in SQLite, with the transition rules.
 */
#include "Peacock/RunStore.hpp"

#include "Peacock/EventJournal.hpp"

#include <algorithm>
#include <functional>
#include <utility>
#include <variant>

namespace peacock {
namespace {

namespace db = TK4CPP::DB;

/// Attempt states after which the attempt never changes again.
bool isFinalAttemptState(std::string_view state) {
    return state == "TERMINATED" || state == "CANCELLED" || state == "START_FAIL" || state == attempt_state::kRefused ||
           state == attempt_state::kRejected || state == attempt_state::kAgentRevoked ||
           state == attempt_state::kDeclaredDead;
}

std::string dbFailure(std::string_view what, const db::Error& error) {
    return std::string(what) + ": " + std::string(db::toString(error.code)) +
           (error.message.empty() ? std::string{} : " (" + error.message + ")");
}

std::string textOf(const db::Value& value) {
    if (const auto* text = std::get_if<std::string>(&value)) {
        return *text;
    }
    return {};
}

std::int64_t intOf(const db::Value& value) {
    if (const auto* number = std::get_if<std::int64_t>(&value)) {
        return *number;
    }
    return 0;
}

constexpr const char* kRunColumns =
    "run_id, submission_id, spec_json, ram_mb, priority, submitted_ms, state, reason, cancel_requested, required_os, "
    "required_tags, retries";

/// SQL list of the attempt states after which the attempt never changes; keep it equal to isFinalAttemptState.
constexpr const char* kFinalAttemptSql =
    "'TERMINATED','CANCELLED','START_FAIL','REFUSED','REJECTED','AGENT_REVOKED','DECLARED_DEAD'";

/// Tags are stored joined by '\n'; the template parser rejects tags that contain it.
std::string joinTags(const std::vector<std::string>& tags) {
    std::string out;
    for (std::size_t i = 0; i < tags.size(); ++i) {
        if (i > 0) {
            out += '\n';
        }
        out += tags[i];
    }
    return out;
}
constexpr const char* kAttemptColumns = "attempt_id, run_id, number, agent_id, state, confirmed";

RunRecord toRun(const std::vector<db::Value>& row) {
    RunRecord run;
    run.runId = textOf(row[0]);
    run.submissionId = textOf(row[1]);
    run.specJson = textOf(row[2]);
    run.ramMb = intOf(row[3]);
    run.priority = intOf(row[4]);
    run.submittedMs = intOf(row[5]);
    run.state = textOf(row[6]);
    run.reason = textOf(row[7]);
    run.cancelRequested = intOf(row[8]) != 0;
    run.requiredOs = textOf(row[9]);
    const std::string joined = textOf(row[10]);
    for (std::size_t start = 0; start < joined.size();) {
        const std::size_t end = joined.find('\n', start);
        const std::size_t stop = end == std::string::npos ? joined.size() : end;
        if (stop > start) {
            run.requiredTags.push_back(joined.substr(start, stop - start));
        }
        start = stop + 1;
    }
    run.retries = intOf(row[11]);
    return run;
}

AttemptRecord toAttempt(const std::vector<db::Value>& row) {
    AttemptRecord attempt;
    attempt.attemptId = textOf(row[0]);
    attempt.runId = textOf(row[1]);
    attempt.number = intOf(row[2]);
    attempt.agentId = textOf(row[3]);
    attempt.state = textOf(row[4]);
    attempt.confirmed = intOf(row[5]) != 0;
    return attempt;
}

/**
 * @brief Runs a list of statements inside one transaction; a failure rolls back.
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

RunStore::RunStore(std::unique_ptr<db::IConnection> connection) : conn_(std::move(connection)) {}

std::expected<std::unique_ptr<RunStore>, std::string> RunStore::open(const std::filesystem::path& dbFile) {
    auto connected = db::connect({"sqlite3", "db=" + dbFile.string()});
    if (!connected) {
        return std::unexpected(dbFailure("open database", connected.error()));
    }
    std::unique_ptr<db::IConnection> conn = std::move(*connected);
    const char* schema[] = {
        "CREATE TABLE IF NOT EXISTS runs ("
        " run_id TEXT PRIMARY KEY,"
        " submission_id TEXT NOT NULL UNIQUE,"
        " spec_json TEXT NOT NULL,"
        " ram_mb INTEGER NOT NULL,"
        " priority INTEGER NOT NULL,"
        " submitted_ms INTEGER NOT NULL,"
        " state TEXT NOT NULL,"
        " reason TEXT NOT NULL DEFAULT '',"
        " cancel_requested INTEGER NOT NULL DEFAULT 0,"
        " required_os TEXT NOT NULL DEFAULT '',"
        " required_tags TEXT NOT NULL DEFAULT '',"
        " retries INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS attempts ("
        " attempt_id TEXT PRIMARY KEY,"
        " run_id TEXT NOT NULL,"
        " number INTEGER NOT NULL,"
        " agent_id TEXT NOT NULL,"
        " state TEXT NOT NULL,"
        " confirmed INTEGER NOT NULL DEFAULT 0,"
        " started_ms INTEGER NOT NULL)",
        "CREATE TABLE IF NOT EXISTS revoked_agents (agent_id TEXT PRIMARY KEY)",
        "CREATE TABLE IF NOT EXISTS dead_agents ("
        " agent_id TEXT PRIMARY KEY,"
        " actor TEXT NOT NULL,"
        " reason TEXT NOT NULL,"
        " declared_ms INTEGER NOT NULL)",
    };
    for (const char* statement : schema) {
        if (auto r = conn->execute(statement); !r) {
            return std::unexpected(dbFailure("create table", r.error()));
        }
    }
    return std::unique_ptr<RunStore>(new RunStore(std::move(conn)));
}

std::expected<Submitted, std::string> RunStore::submit(std::string_view submissionId, const JobSpec& job,
                                                       std::int64_t nowMs) {
    if (!isValidAgentId(submissionId)) {
        return std::unexpected("submission id must be 1 to 64 characters from [A-Za-z0-9_-]");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string spec = serializeDispatchSpec(job);
    auto known = conn_->query(std::string("SELECT run_id, spec_json FROM runs WHERE submission_id = :s"),
                              {{"s", std::string(submissionId)}});
    if (!known) {
        return std::unexpected(dbFailure("read submission", known.error()));
    }
    if (!known->rows.empty()) {
        Submitted again;
        if (textOf(known->rows.front()[1]) == spec) {
            again.runId = textOf(known->rows.front()[0]);
            again.created = false;
        } else {
            again.conflict = true;
        }
        return again;
    }

    Submitted created;
    created.runId = "run-" + newIdentifier();
    created.created = true;
    auto inserted = conn_->execute(
        "INSERT INTO runs (run_id, submission_id, spec_json, ram_mb, priority, submitted_ms, state, reason, "
        "cancel_requested, required_os, required_tags, retries)"
        " VALUES (:run, :sub, :spec, :ram, :prio, :at, 'QUEUED', '', 0, :os, :tags, 0)",
        {{"run", created.runId},
         {"sub", std::string(submissionId)},
         {"spec", spec},
         {"ram", job.ramMb},
         {"prio", job.priority},
         {"at", nowMs},
         {"os", job.requiredOs},
         {"tags", joinTags(job.requiredTags)}});
    if (!inserted) {
        return std::unexpected(dbFailure("insert run", inserted.error()));
    }
    return created;
}

std::expected<std::optional<RunRecord>, std::string> RunStore::run(std::string_view runId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(std::string("SELECT ") + kRunColumns + " FROM runs WHERE run_id = :r",
                             {{"r", std::string(runId)}});
    if (!rows) {
        return std::unexpected(dbFailure("read run", rows.error()));
    }
    if (rows->rows.empty()) {
        return std::optional<RunRecord>{};
    }
    return std::optional<RunRecord>(toRun(rows->rows.front()));
}

std::expected<std::vector<AttemptRecord>, std::string> RunStore::attempts(std::string_view runId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(std::string("SELECT ") + kAttemptColumns +
                                 " FROM attempts WHERE run_id = :r ORDER BY number",
                             {{"r", std::string(runId)}});
    if (!rows) {
        return std::unexpected(dbFailure("read attempts", rows.error()));
    }
    std::vector<AttemptRecord> out;
    for (const auto& row : rows->rows) {
        out.push_back(toAttempt(row));
    }
    return out;
}

std::expected<std::optional<AttemptRecord>, std::string> RunStore::attempt(std::string_view attemptId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(std::string("SELECT ") + kAttemptColumns + " FROM attempts WHERE attempt_id = :a",
                             {{"a", std::string(attemptId)}});
    if (!rows) {
        return std::unexpected(dbFailure("read attempt", rows.error()));
    }
    if (rows->rows.empty()) {
        return std::optional<AttemptRecord>{};
    }
    return std::optional<AttemptRecord>(toAttempt(rows->rows.front()));
}

std::expected<std::vector<RunRecord>, std::string> RunStore::queued() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(std::string("SELECT ") + kRunColumns +
                                 " FROM runs WHERE state = 'QUEUED' ORDER BY priority DESC, submitted_ms ASC, run_id ASC",
                             {});
    if (!rows) {
        return std::unexpected(dbFailure("read queue", rows.error()));
    }
    std::vector<RunRecord> out;
    for (const auto& row : rows->rows) {
        out.push_back(toRun(row));
    }
    return out;
}

std::expected<AttemptRecord, std::string> RunStore::beginAttempt(std::string_view runId, std::string_view agentId,
                                                                 std::int64_t nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    AttemptRecord created;
    const auto done = inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        auto current = conn_->query(std::string("SELECT state FROM runs WHERE run_id = :r"),
                                    {{"r", std::string(runId)}});
        if (!current) {
            return std::unexpected(dbFailure("read run", current.error()));
        }
        if (current->rows.empty() || textOf(current->rows.front()[0]) != run_state::kQueued) {
            return std::unexpected(std::string("run is not queued"));
        }
        auto last = conn_->query(std::string("SELECT COALESCE(MAX(number), 0) FROM attempts WHERE run_id = :r"),
                                 {{"r", std::string(runId)}});
        if (!last) {
            return std::unexpected(dbFailure("read attempt number", last.error()));
        }
        const std::int64_t number = intOf(last->rows.front()[0]) + 1;
        created.runId = std::string(runId);
        created.number = number;
        created.attemptId = std::string(runId) + "-a" + std::to_string(number);
        created.agentId = std::string(agentId);
        created.state = attempt_state::kDispatched;
        created.confirmed = false;
        if (auto r = conn_->execute(
                "INSERT INTO attempts (attempt_id, run_id, number, agent_id, state, confirmed, started_ms)"
                " VALUES (:a, :r, :n, :g, 'DISPATCHED', 0, :t)",
                {{"a", created.attemptId},
                 {"r", created.runId},
                 {"n", number},
                 {"g", created.agentId},
                 {"t", nowMs}});
            !r) {
            return std::unexpected(dbFailure("insert attempt", r.error()));
        }
        if (auto r = conn_->execute("UPDATE runs SET state = 'DISPATCHED', reason = '' WHERE run_id = :r",
                                    {{"r", std::string(runId)}});
            !r) {
            return std::unexpected(dbFailure("dispatch run", r.error()));
        }
        return {};
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return created;
}

std::expected<std::vector<AttemptRecord>, std::string> RunStore::unconfirmed() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(
        "SELECT a.attempt_id, a.run_id, a.number, a.agent_id, a.state, a.confirmed FROM attempts a"
        " JOIN runs r ON r.run_id = a.run_id"
        " WHERE a.confirmed = 0 AND a.state = 'DISPATCHED' AND r.state = 'DISPATCHED'"
        " ORDER BY a.started_ms, a.attempt_id",
        {});
    if (!rows) {
        return std::unexpected(dbFailure("read unconfirmed attempts", rows.error()));
    }
    std::vector<AttemptRecord> out;
    for (const auto& row : rows->rows) {
        out.push_back(toAttempt(row));
    }
    return out;
}

std::expected<void, std::string> RunStore::confirm(std::string_view attemptId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto r = conn_->execute("UPDATE attempts SET confirmed = 1 WHERE attempt_id = :a", {{"a", std::string(attemptId)}});
    if (!r) {
        return std::unexpected(dbFailure("confirm attempt", r.error()));
    }
    return {};
}

std::expected<void, std::string> RunStore::closeAttempt(std::string_view attemptId, std::string_view state,
                                                        std::string_view runState, std::string_view reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    return inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        auto runRow = conn_->query("SELECT run_id FROM attempts WHERE attempt_id = :a", {{"a", std::string(attemptId)}});
        if (!runRow) {
            return std::unexpected(dbFailure("read attempt", runRow.error()));
        }
        if (runRow->rows.empty()) {
            return std::unexpected(std::string("attempt not found"));
        }
        const std::string runId = textOf(runRow->rows.front()[0]);
        if (auto r = conn_->execute("UPDATE attempts SET state = :s WHERE attempt_id = :a",
                                    {{"s", std::string(state)}, {"a", std::string(attemptId)}});
            !r) {
            return std::unexpected(dbFailure("close attempt", r.error()));
        }
        if (auto r = conn_->execute("UPDATE runs SET state = :s, reason = :why WHERE run_id = :r",
                                    {{"s", std::string(runState)}, {"why", std::string(reason)}, {"r", runId}});
            !r) {
            return std::unexpected(dbFailure("update run", r.error()));
        }
        return {};
    });
}

std::expected<void, std::string> RunStore::revokeAgent(std::string_view agentId) {
    std::lock_guard<std::mutex> lock(mutex_);
    return inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        const std::string id(agentId);
        // Unfinished attempts only: a final attempt keeps its state.
        const std::string unfinished = std::string("agent_id = :a AND state NOT IN (") + kFinalAttemptSql + ")";
        if (auto r = conn_->execute("INSERT OR IGNORE INTO revoked_agents (agent_id) VALUES (:a)", {{"a", id}}); !r) {
            return std::unexpected(dbFailure("record revocation", r.error()));
        }
        // Runs first: they are selected through the attempts, which change in the next statement.
        if (auto r = conn_->execute(
                std::string("UPDATE runs SET state = 'AGENT_REVOKED', reason = 'agent revoked' WHERE state = 'DISPATCHED' "
                            "AND run_id IN (SELECT run_id FROM attempts WHERE ") + unfinished + ")",
                {{"a", id}});
            !r) {
            return std::unexpected(dbFailure("revoke runs", r.error()));
        }
        if (auto r = conn_->execute(std::string("UPDATE attempts SET state = 'AGENT_REVOKED' WHERE ") + unfinished,
                                    {{"a", id}});
            !r) {
            return std::unexpected(dbFailure("revoke attempts", r.error()));
        }
        return {};
    });
}

std::expected<bool, std::string> RunStore::agentRevoked(std::string_view agentId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query("SELECT agent_id FROM revoked_agents WHERE agent_id = :a", {{"a", std::string(agentId)}});
    if (!rows) {
        return std::unexpected(dbFailure("read revocation", rows.error()));
    }
    return !rows->rows.empty();
}

std::expected<std::size_t, std::string> RunStore::declareAgentDead(std::string_view agentId, std::string_view actor,
                                                                   std::string_view reason, std::int64_t nowMs,
                                                                   std::int64_t maxAttempts) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t settled = 0;
    const auto done = inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        const std::string id(agentId);
        const std::string unfinished = std::string("agent_id = :a AND state NOT IN (") + kFinalAttemptSql + ")";
        if (auto r = conn_->execute(
                "INSERT OR IGNORE INTO dead_agents (agent_id, actor, reason, declared_ms) VALUES (:a, :actor, :why, :at)",
                {{"a", id}, {"actor", std::string(actor)}, {"why", std::string(reason)}, {"at", nowMs}});
            !r) {
            return std::unexpected(dbFailure("record declaration", r.error()));
        }
        auto rows = conn_->query(std::string("SELECT run_id, retries FROM runs WHERE state = 'DISPATCHED' AND run_id IN "
                                             "(SELECT run_id FROM attempts WHERE ") + unfinished + ")",
                                 {{"a", id}});
        if (!rows) {
            return std::unexpected(dbFailure("read runs of the agent", rows.error()));
        }
        for (const auto& row : rows->rows) {
            const std::int64_t retries = intOf(row[1]) + 1;
            const bool again = retries < maxAttempts;
            if (auto r = conn_->execute(
                    "UPDATE runs SET state = :s, reason = :why, retries = :n WHERE run_id = :r",
                    {{"s", std::string(again ? "QUEUED" : "INFRA")},
                     {"why", std::string(again ? "AGENT_DECLARED_DEAD" : "agent declared dead")},
                     {"n", retries},
                     {"r", textOf(row[0])}});
                !r) {
                return std::unexpected(dbFailure("settle run", r.error()));
            }
            ++settled;
        }
        if (auto r = conn_->execute(std::string("UPDATE attempts SET state = 'DECLARED_DEAD' WHERE ") + unfinished,
                                    {{"a", id}});
            !r) {
            return std::unexpected(dbFailure("settle attempts", r.error()));
        }
        return {};
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return settled;
}

std::expected<bool, std::string> RunStore::agentExcluded(std::string_view agentId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(
        "SELECT (SELECT COUNT(*) FROM revoked_agents WHERE agent_id = :a) + "
        "(SELECT COUNT(*) FROM dead_agents WHERE agent_id = :a)",
        {{"a", std::string(agentId)}});
    if (!rows) {
        return std::unexpected(dbFailure("read exclusions", rows.error()));
    }
    return !rows->rows.empty() && intOf(rows->rows.front()[0]) > 0;
}

std::expected<void, std::string> RunStore::setQueuedReason(std::string_view runId, std::string_view reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto r = conn_->execute("UPDATE runs SET reason = :why WHERE run_id = :r AND state = 'QUEUED'",
                                {{"why", std::string(reason)}, {"r", std::string(runId)}});
        !r) {
        return std::unexpected(dbFailure("set reason", r.error()));
    }
    return {};
}

std::expected<std::string, std::string> RunStore::requestCancel(std::string_view runId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string outcome;
    const auto done = inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        auto current = conn_->query("SELECT state FROM runs WHERE run_id = :r", {{"r", std::string(runId)}});
        if (!current) {
            return std::unexpected(dbFailure("read run", current.error()));
        }
        if (current->rows.empty()) {
            return std::unexpected(std::string("run not found"));
        }
        const std::string state = textOf(current->rows.front()[0]);
        if (state == run_state::kQueued) {
            if (auto r = conn_->execute("UPDATE runs SET state = 'CANCELLED', reason = '' WHERE run_id = :r",
                                        {{"r", std::string(runId)}});
                !r) {
                return std::unexpected(dbFailure("cancel run", r.error()));
            }
            outcome = run_state::kCancelled;
            return {};
        }
        if (state == run_state::kDispatched) {
            if (auto r = conn_->execute("UPDATE runs SET cancel_requested = 1 WHERE run_id = :r",
                                        {{"r", std::string(runId)}});
                !r) {
                return std::unexpected(dbFailure("request cancel", r.error()));
            }
            outcome = run_state::kDispatched;
            return {};
        }
        return std::unexpected("run is already " + state);
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return outcome;
}

std::expected<std::vector<AttemptRecord>, std::string> RunStore::attemptsToCancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto rows = conn_->query(
        "SELECT a.attempt_id, a.run_id, a.number, a.agent_id, a.state, a.confirmed FROM attempts a"
        " JOIN runs r ON r.run_id = a.run_id"
        " WHERE r.cancel_requested = 1 AND r.state = 'DISPATCHED'"
        " AND a.number = (SELECT MAX(b.number) FROM attempts b WHERE b.run_id = a.run_id)",
        {});
    if (!rows) {
        return std::unexpected(dbFailure("read cancellations", rows.error()));
    }
    std::vector<AttemptRecord> out;
    for (const auto& row : rows->rows) {
        AttemptRecord attempt = toAttempt(row);
        if (!isFinalAttemptState(attempt.state)) {
            out.push_back(std::move(attempt));
        }
    }
    return out;
}

std::expected<void, std::string> RunStore::applyAgentState(std::string_view agentId, std::string_view attemptId,
                                                           std::string_view state, std::int64_t maxStartFailures) {
    std::lock_guard<std::mutex> lock(mutex_);
    return inTransaction(*conn_, [&]() -> std::expected<void, std::string> {
        auto rows = conn_->query(std::string("SELECT ") + kAttemptColumns + " FROM attempts WHERE attempt_id = :a",
                                 {{"a", std::string(attemptId)}});
        if (!rows) {
            return std::unexpected(dbFailure("read attempt", rows.error()));
        }
        if (rows->rows.empty()) {
            return {};  // not one of ours: nothing to apply
        }
        const AttemptRecord attempt = toAttempt(rows->rows.front());
        if (attempt.agentId != agentId || isFinalAttemptState(attempt.state)) {
            return {};  // another agent's attempt, or one that is already final
        }
        if (auto r = conn_->execute("UPDATE attempts SET state = :s, confirmed = 1 WHERE attempt_id = :a",
                                    {{"s", std::string(state)}, {"a", std::string(attemptId)}});
            !r) {
            return std::unexpected(dbFailure("update attempt", r.error()));
        }

        auto runRows = conn_->query("SELECT state, cancel_requested FROM runs WHERE run_id = :r",
                                    {{"r", attempt.runId}});
        if (!runRows) {
            return std::unexpected(dbFailure("read run", runRows.error()));
        }
        if (runRows->rows.empty()) {
            return {};
        }
        const std::string runState = textOf(runRows->rows.front()[0]);
        const bool cancelRequested = intOf(runRows->rows.front()[1]) != 0;
        if (runState != run_state::kDispatched) {
            return {};  // the run already has its outcome; the attempt's state is kept, the run is not moved
        }

        std::string next;
        std::string reason;
        if (state == "TERMINATED") {
            next = cancelRequested ? run_state::kCancelled : run_state::kTerminated;
        } else if (state == "CANCELLED") {
            next = run_state::kCancelled;
        } else if (state == "START_FAIL") {
            if (cancelRequested) {
                next = run_state::kCancelled;
            } else {
                auto failures = conn_->query(
                    "SELECT COUNT(*) FROM attempts WHERE run_id = :r AND state = 'START_FAIL'", {{"r", attempt.runId}});
                if (!failures) {
                    return std::unexpected(dbFailure("count start failures", failures.error()));
                }
                if (intOf(failures->rows.front()[0]) >= maxStartFailures) {
                    next = run_state::kInfra;
                    reason = "START_FAIL";
                } else {
                    next = run_state::kQueued;
                    reason = "START_FAIL";
                }
            }
        } else {
            return {};  // ACCEPTED, RUNNING, NOT_CONFIRMED, CORRUPT: the run stays DISPATCHED
        }
        if (auto r = conn_->execute("UPDATE runs SET state = :s, reason = :why WHERE run_id = :r",
                                    {{"s", next}, {"why", reason}, {"r", attempt.runId}});
            !r) {
            return std::unexpected(dbFailure("update run", r.error()));
        }
        return {};
    });
}

}  // namespace peacock
