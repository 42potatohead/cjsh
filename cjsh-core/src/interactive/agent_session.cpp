/*
  agent_session.cpp

  This file is part of cjsh, CJ's Shell

  MIT License

  Copyright (c) 2026 Caden Finley

  Permission is hereby granted, free of charge, to any person obtaining a copy
  of this software and associated documentation files (the "Software"), to deal
  in the Software without restriction, including without limitation the rights
  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  copies of the Software, and to permit persons to whom the Software is
  furnished to do so, subject to the following conditions:

  The above copyright notice and this permission notice shall be included in all
  copies or substantial portions of the Software.

  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
  SOFTWARE.
*/

#include "agent_session.h"

#include <sys/types.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "agent_json.h"
#include "agent_review.h"
#include "agent_transport.h"
#include "isocline.h"
#include "main_loop.h"
#include "numeric_utils.h"
#include "prompt.h"
#include "unicode.h"

namespace agent_session {
namespace {
using agent_json::quote;
using agent_json::Value;

constexpr size_t max_line = 16384;
constexpr size_t max_transcript = 256 * 1024;

std::string request_key(const Value& id) {
    return id.is('"') ? quote(id.text) : std::string(id.raw);
}

struct Stream {
    std::string prefix;
    std::string fragment;
    size_t published{0};
    std::uint64_t checksum{0};
    enum class Escape : std::uint8_t {
        Text,
        Start,
        Csi,
        String,
        EndString
    };
    Escape escape{Escape::Text};

    // Compare the final item with the printed prefix without retaining the transcript.
    static std::uint64_t digest(std::string_view text, std::uint64_t value = 0) {
        for (unsigned char byte : text) {
            value = value * 131 + byte;
        }
        return value;
    }

    // Keep escape state across deltas so an OSC payload never becomes visible text.
    std::string clean(std::string_view input) {
        std::string result;
        while (!input.empty()) {
            unicode_codepoint_t c;
            ssize_t size;
            if (!unicode_decode_utf8(reinterpret_cast<const uint8_t*>(input.data()),
                                     static_cast<ssize_t>(input.size()), &c, &size)) {
                input.remove_prefix(1);
                continue;
            }
            const auto bytes = input.substr(0, static_cast<size_t>(size));
            input.remove_prefix(bytes.size());
            if (escape == Escape::String || escape == Escape::EndString) {
                if (c == 7 || c == 0x9c || (escape == Escape::EndString && c == '\\')) {
                    escape = Escape::Text;
                } else {
                    escape = c == 27 ? Escape::EndString : Escape::String;
                }
            } else if (c == 27) {
                escape = Escape::Start;
            } else if (escape == Escape::Csi) {
                if (c >= 0x40 && c <= 0x7e) {
                    escape = Escape::Text;
                }
            } else if (escape == Escape::Start || (c >= 0x80 && c < 0xa0)) {
                if (c >= 0x80) {
                    c -= 0x40;
                }
                if (c == '[') {
                    escape = Escape::Csi;
                } else if (c == ']' || c == 'P' || c == '_' || c == '^' || c == 'X') {
                    escape = Escape::String;
                } else {
                    escape = Escape::Text;
                }
            } else if (!unicode_is_control_codepoint(c) || c == '\n' || c == '\t') {
                result += bytes;
            }
        }
        return result;
    }
};

std::string working_directory() {
    std::error_code error;
    auto path = std::filesystem::current_path(error);
    return error ? std::string() : path.string();
}

// A status label must fit on a short line and end between UTF-8 characters.
std::string brief(std::string_view text) {
    if (text.size() <= 120) {
        return Stream{}.clean(text);
    }
    size_t end = 117;
    while ((text[end] & 0xc0) == 0x80) {
        --end;
    }
    return Stream{}.clean(text.substr(0, end)) + "...";
}

std::string tool_text(std::string_view title) {
    auto name = brief(title);
    // Keep script bodies out of the activity row and the transcript.
    if (const auto end = name.find('\n'); end != std::string::npos) {
        const bool more = name.find_first_not_of(" \t\n", end) != std::string::npos;
        name.resize(end);
        if (more) {
            name += " ...";
        }
    }
    std::replace(name.begin(), name.end(), '\t', ' ');
    return name;
}

std::string count_text(const Value& value) {
    const auto raw = value.raw;
    return raw.size() <= 20 && raw.find_first_not_of("0123456789") == std::string_view::npos
               ? std::string(raw)
               : "";
}

std::string quota_window(const Value& window) {
    long used;
    if (!numeric_utils::parse_long_strict(window["usedPercent"].raw, used) || used < 0 ||
        used > 100) {
        return {};
    }
    std::string duration;
    long minutes;
    if (numeric_utils::parse_long_strict(window["windowDurationMins"].raw, minutes) &&
        minutes > 0) {
        duration = minutes % 1440 == 0 ? std::to_string(minutes / 1440) + "d "
                   : minutes % 60 == 0 ? std::to_string(minutes / 60) + "h "
                                       : std::to_string(minutes) + "m ";
    }
    return duration + std::to_string(100 - used) + "%";
}

void read_acp_options(const Value& options, std::string& model, std::string& effort) {
    // Each ACP update replaces the complete set of options.
    effort.clear();
    for (const auto& option : options.items) {
        const auto& category = option["category"].text;
        const auto& id = option["id"].text;
        const auto& value = option["currentValue"].text;
        if ((category == "model" || id == "model") && !value.empty()) {
            model = brief(value);
        } else if (category == "thought_level" || id == "thought_level" || id == "effort") {
            effort = brief(value);
        }
    }
}

struct Session {
    explicit Session(const Config& config)
        : label("[" + config.name + "] "),
          directory(working_directory()),
          review_key(config.review_key),
          acp(config.protocol == "acp"),
          steering(config.steering),
          model(config.model) {
    }

    const pid_t owner{getpid()};
    const std::string label;
    const std::string directory;
    const std::string review_key;
    std::string previous_directory;
    Transport transport;
    std::mutex mutex;
    std::string resume_id;
    std::string thread;
    std::string turn;
    std::string request;
    std::string request_id;
    std::string interrupt_id;
    std::string limits_id;
    unsigned sequence{0};
    bool failed{false};
    bool cancelling{false};
    std::string query, entry, draft;
    const bool acp;
    const bool steering;
    std::string model, effort;
    std::string restore_method, last_cursor, commands;
    std::deque<std::string> saved_entries;
    std::deque<std::string> lines;
    size_t queued{0};
    bool omitted{false};
    bool wake_pending{false};
    std::map<std::string, Stream> streams;
    struct Tool {
        std::string title, kind, path;
    };
    std::map<std::string, Tool> tools;
    std::string preview;
    std::chrono::steady_clock::time_point started;
    std::string action, detail, active_item, plan;
    std::string tokens, primary, secondary, cost;
    Display displayed;  // Only the editor reads and writes this snapshot.
    std::deque<Review> pending;
    std::map<std::string, std::string> changes;
    unsigned review_serial{0};
    unsigned armed{0};
    unsigned long confirm_key{0};
    size_t confirm_choice{0};

    bool busy() const {
        return !failed && (!turn.empty() || !request.empty());
    }

    std::string stats(bool compact = false) const {
        std::string result;
        auto add = [&](const std::string& field) {
            if (!result.empty()) {
                result += " · ";
            }
            result += field;
        };
        if (!model.empty() && !thread.empty() && request != "session/set_model") {
            add((compact ? "" : "Model ") + brief(model));
        }
        if (!effort.empty()) {
            add((compact ? "" : "Effort ") + effort);
        }
        if (!tokens.empty()) {
            if (acp) {
                add(compact ? tokens + " ctx" : "Context " + tokens + " tokens");
            } else {
                add(compact ? tokens + " tok" : "Tokens " + tokens);
            }
        }
        if (!primary.empty() || !secondary.empty()) {
            std::string limits = primary;
            if (!primary.empty() && !secondary.empty()) {
                limits += compact ? ", " : " left, ";
            }
            add((compact ? "" : "Quota ") + limits + secondary + " left");
        }
        if (!cost.empty()) {
            add((compact ? "" : "Cost ") + cost);
        }
        return prompt::caret_notation(result, false);
    }

    Display snapshot() const {
        if (failed) {
            return {};
        }
        Display display{started, {}, {}, stats(), stats(true)};
        if (!busy()) {
            return display;
        }
        if (cancelling) {
            display.action = "Interrupting";
        } else if (!pending.empty()) {
            display.action = "Review";
            display.detail = review_key + " (" + std::to_string(pending.size()) + " pending)";
        } else if (turn.empty()) {
            display.action = thread.empty() && !resume_id.empty() ? "Resuming" : "Starting";
        } else if (!action.empty()) {
            display.action = action;
            display.detail = preview.empty() ? detail : preview;
        } else if (!plan.empty()) {
            display.action = "Following plan";
            display.detail = plan;
        } else {
            display.action = "Thinking";
        }
        return display;
    }

    void activity(std::string_view id, std::string_view name, std::string_view description = {}) {
        active_item = id;
        action = name;
        detail = brief(description);
        preview.clear();
    }

    void update_plan(const Value& entries) {
        plan.clear();
        for (const auto& step : entries.items) {
            if (step["status"].text == (acp ? "in_progress" : "inProgress")) {
                plan = brief(step[acp ? "content" : "step"].text);
                break;
            }
        }
    }

    void update_limits(const Value& limits) {
        const auto& bucket = limits["limitId"].text;
        if (!bucket.empty() && bucket != "codex") {
            return;
        }
        limits_id.clear();
        primary = quota_window(limits["primary"]);
        secondary = quota_window(limits["secondary"]);
    }

    void notice(std::string_view text, std::string_view prefix = {}) {
        lines.emplace_back(prefix.empty() ? std::string_view(label) : prefix);
        lines.back() += prompt::caret_notation(text, true);
        queued += lines.back().size();
    }

    void line(std::string_view text, std::string_view prefix = {}) {
        if (omitted) {
            return;
        }
        if (text.size() > max_line || lines.size() >= 1024 ||
            queued + text.size() > max_transcript) {
            omitted = true;
            notice("cjsh omitted excess output.");
        } else {
            notice(text, prefix);
        }
    }

    void start_tool(const std::string& id, std::string_view action_name, std::string_view title) {
        if (title.empty() && active_item == id) {
            return;
        }
        activity(id, action_name, tool_text(title));
        // A later update can omit the title, even when several tools run together.
        if (!detail.empty() && (tools.size() < 64 || tools.count(id))) {
            tools[id].title = detail;
        }
    }

    std::string tool_path(std::string_view path) const {
        if (path.size() > directory.size() && path[directory.size()] == '/' &&
            path.substr(0, directory.size()) == directory) {
            path.remove_prefix(directory.size() + 1);
        }
        return brief(path);
    }

    void tool_result(const std::string& id, const Value& result, std::string verb,
                     std::string_view title) {
        auto saved = tools.extract(id);
        if (!saved.empty()) {
            const auto& tool = saved.mapped();
            if (title.empty()) {
                title = tool.title;
            }
            if (verb.empty() && !tool.path.empty()) {
                if (tool.kind == "read") {
                    verb = "Read";
                } else if (tool.kind == "edit") {
                    verb = "Edited";
                } else if (tool.kind == "delete") {
                    verb = "Deleted";
                }
                if (!verb.empty()) {
                    title = tool.path;
                }
            }
        }
        const auto& status = result["status"].text;
        if (status == "declined") {
            verb = "Declined";
        } else if (status == "interrupted") {
            verb = "Interrupted";
        } else if (status == "failed" || result["success"].raw == "false") {
            verb = "Failed";
        }
        auto name = tool_text(title);
        if (name.empty()) {
            name = "tool";
        }
        std::string summary = verb.empty() ? name : verb + " " + name;
        long code;
        if (numeric_utils::parse_long_strict(result["exitCode"].raw, code) && code != 0) {
            summary += " (exit " + std::to_string(code) + ")";
        }
        line(summary, "  • ");
    }

    void publish(Stream& stream, bool newline) {
        if (stream.fragment.empty()) {
            line({}, "\n");
        } else {
            line(stream.fragment, stream.prefix);
            std::fill(stream.prefix.begin(), stream.prefix.end(), ' ');
        }
        if (newline) {
            stream.fragment.push_back('\n');
        }
        stream.published += stream.fragment.size();
        stream.checksum = Stream::digest(stream.fragment, stream.checksum);
        stream.fragment.clear();
    }

    void append_text(Stream& stream, std::string_view text) {
        if (stream.prefix.empty()) {
            stream.prefix = prompt::format_time("%H:%M:%S  ");
        }
        while (!text.empty()) {
            const size_t end = text.find('\n');
            auto part = text.substr(0, end);
            while (stream.fragment.size() + part.size() > max_line) {
                size_t cut = max_line - stream.fragment.size();
                while (cut > 0 && (part[cut] & 0xc0) == 0x80) {
                    --cut;
                }
                stream.fragment.append(part.substr(0, cut));
                publish(stream, false);
                part.remove_prefix(cut);
            }
            stream.fragment.append(part);
            if (end == std::string_view::npos) {
                break;
            }
            publish(stream, true);
            text.remove_prefix(end + 1);
        }
        const auto& fragment = stream.fragment;
        size_t start = fragment.size() > 120 ? fragment.size() - 120 : 0;
        while (start < fragment.size() && (fragment[start] & 0xc0) == 0x80) {
            ++start;
        }
        preview = fragment.substr(start);
    }

    void append(Stream& stream, std::string_view raw) {
        append_text(stream, stream.clean(raw));
    }

    void finish(Stream& stream, std::string_view final_text = {}) {
        if (!final_text.empty()) {
            auto clean = Stream{}.clean(final_text);
            if (!clean.empty() && clean.back() != '\n') {
                clean.push_back('\n');
            }
            std::string_view remaining(clean);
            if (remaining.size() >= stream.published &&
                Stream::digest(remaining.substr(0, stream.published)) == stream.checksum) {
                remaining.remove_prefix(stream.published);
            } else {
                line("The server revised earlier output.");
                stream.prefix.clear();
            }
            stream.fragment.clear();
            append_text(stream, remaining);
        }
        if (!stream.fragment.empty()) {
            publish(stream, false);
        }
        preview.clear();
    }

    void flush() {
        for (auto& [id, stream] : streams) {
            finish(stream);
        }
        streams.clear();
        tools.clear();
        activity({}, {});
        plan.clear();
        changes.clear();
        pending.clear();
        armed = 0;
    }

    void reject() {
        if (!entry.empty()) {
            draft = std::move(entry);
            entry.clear();
            query.clear();
            notice("Press " + review_key + " on an empty prompt to recover your draft.");
        }
        request.clear();
        request_id.clear();
    }

    void wake_editor() {
        if (!wake_pending) {
            wake_pending = true;
            ic_notify_readline();
        }
    }

    bool fail() {
        failed = true;
        flush();
        reject();
        notice("Session lost. Check any changes before you start another session.");
        wake_editor();
        return false;
    }

    bool send(const std::string& json) {
        return transport.send(acp ? "{\"jsonrpc\":\"2.0\"," + json.substr(1) : json) || fail();
    }

    bool rpc(const std::string& method, const std::string& params) {
        request = method;
        request_id = std::to_string(++sequence);
        return send("{\"id\":" + request_id + ",\"method\":" + quote(method) +
                    ",\"params\":" + params + "}");
    }

    bool same_directory(const std::string& cwd) const {
        std::error_code error;
        return !cwd.empty() && cwd.front() == '/' && cwd.find('\0') == std::string::npos &&
               std::filesystem::equivalent(cwd, directory, error);
    }

    bool prompt() {
        if (acp) {
            if (!rpc("session/prompt",
                     "{\"sessionId\":" + quote(thread) +
                         ",\"prompt\":[{\"type\":\"text\",\"text\":" + quote(query) + "}]}")) {
                return false;
            }
            if (turn.empty()) {
                turn = request_id;
            }
            return true;
        }
        std::string params = "{\"threadId\":" + quote(thread) +
                             ",\"input\":[{\"type\":\"text\",\"text\":" + quote(query) + "} ]";
        if (!turn.empty()) {
            params += ",\"expectedTurnId\":" + quote(turn);
        }
        return rpc(turn.empty() ? "turn/start" : "turn/steer", params + "}");
    }

    void accept() {
        if (!entry.empty()) {
            saved_entries.push_back(std::move(entry));
            entry.clear();
        }
        query.clear();
        request.clear();
        request_id.clear();
    }

    void finish_turn(const std::string& status) {
        flush();
        if (status != "completed") {
            notice(status == "interrupted" ? "Turn interrupted." : "Turn failed.");
        }
        turn.clear();
        cancelling = false;
        interrupt_id.clear();
    }

    bool acp_response(const Value& message) {
        const auto id = message["id"].raw;
        const auto& result = message["result"];
        if (id == turn && !turn.empty()) {
            // Either outstanding ACP prompt can finish first during steering.
            if (request == "session/prompt" && request_id != turn) {
                turn = request_id;
                return true;
            }
            if (request_id == turn) {
                if (result.is('{')) {
                    accept();
                } else {
                    reject();
                }
            }
            const auto& reason = result["stopReason"].text;
            if (message["error"]["code"].raw == "-32000") {
                line("Sign in to the harness before you send a prompt.");
            }
            if (reason != "end_turn" && reason != "cancelled" && !reason.empty()) {
                line("Stop reason " + reason);
            }
            finish_turn(reason == "end_turn"    ? "completed"
                        : reason == "cancelled" ? "interrupted"
                                                : "failed");
            return true;
        }
        if (id != request_id) {
            return true;
        }
        if (request == "session/prompt") {
            if (result.is('{')) {
                accept();
            } else {
                reject();
                notice("The harness rejected the steering message.");
            }
            return true;
        }
        if (!result.is('{')) {
            if (message["error"]["code"].raw == "-32000") {
                notice("Sign in to the harness before you start a session.");
            }
            return fail();
        }
        const auto context = "\"cwd\":" + quote(directory);
        if (request == "initialize") {
            if (result["protocolVersion"].raw != "1") {
                return fail();
            }
            if (resume_id.empty()) {
                return rpc("session/new", "{" + context + ",\"mcpServers\":[]}");
            }
            const auto& capabilities = result["agentCapabilities"];
            const auto& sessions = capabilities["sessionCapabilities"];
            if (sessions["resume"].is('{')) {
                restore_method = "session/resume";
            } else if (capabilities["loadSession"].raw == "true") {
                restore_method = "session/load";
            }
            if (restore_method.empty() || !sessions["list"].is('{')) {
                notice("The harness cannot verify and resume this session.");
                return fail();
            }
            return rpc("session/list", "{" + context + "}");
        }
        if (request == "session/list") {
            for (const auto& session : result["sessions"].items) {
                if (session["sessionId"].text == resume_id && same_directory(session["cwd"].text)) {
                    return rpc(restore_method, "{" + context + ",\"sessionId\":" +
                                                   quote(resume_id) + ",\"mcpServers\":[]}");
                }
            }
            const auto& cursor = result["nextCursor"].text;
            if (!cursor.empty() && cursor.size() <= 1024 && cursor != last_cursor) {
                last_cursor = cursor;
                return rpc("session/list", "{" + context + ",\"cursor\":" + quote(cursor) + "}");
            }
            notice("The harness did not list this session in the current directory.");
            return fail();
        }
        if (request == "session/set_model") {
            return prompt();
        }
        const auto& returned_id = result["sessionId"].text;
        if ((!returned_id.empty() && !resume_id.empty() && returned_id != resume_id) ||
            (!result["cwd"].text.empty() && !same_directory(result["cwd"].text))) {
            notice("The harness returned a different session or directory.");
            return fail();
        }
        thread = resume_id.empty() ? returned_id : resume_id;
        if (thread.empty() || thread.size() > 256) {
            return fail();
        }
        if (!resume_id.empty()) {
            notice("Resumed the saved session without replaying its transcript.");
        }
        const auto& models = result["models"];
        auto current = models["currentModelId"].text;
        read_acp_options(result["configOptions"], current, effort);
        if (model.empty()) {
            model = brief(current);
        } else if (model != current) {
            const auto& available = models["availableModels"].items;
            if (std::none_of(available.begin(), available.end(), [&](const Value& option) {
                    return option["modelId"].text == model;
                })) {
                notice("The harness did not offer the requested model.");
                return fail();
            }
            effort.clear();
            return rpc("session/set_model",
                       "{\"sessionId\":" + quote(thread) + ",\"modelId\":" + quote(model) + "}");
        }
        return prompt();
    }

    bool acp_event(const Value& params) {
        if (thread.empty() || thread != params["sessionId"].text) {
            return true;
        }
        const auto& update = params["update"];
        const auto& kind = update["sessionUpdate"].text;
        if (kind == "usage_update") {
            const auto used = count_text(update["used"]);
            const auto size = count_text(update["size"]);
            if (!used.empty() && !size.empty()) {
                tokens = used + "/" + size;
            }
            const auto& price = update["cost"];
            const auto amount = price["amount"].raw;
            const auto& currency = price["currency"].text;
            if (!amount.empty() && amount.size() <= 24 && amount.front() >= '0' &&
                amount.front() <= '9' && !currency.empty() && currency.size() <= 20) {
                cost = std::string(amount) + " " + brief(currency);
            }
            return true;
        }
        if (kind == "config_option_update") {
            read_acp_options(update["configOptions"], model, effort);
            return true;
        }
        if (kind == "available_commands_update") {
            commands.clear();
            for (const auto& command : update["availableCommands"].items) {
                const auto& name = command["name"].text;
                if (!name.empty() && commands.size() + name.size() < 2048) {
                    commands += " /" + name;
                }
            }
            return true;
        }
        if (turn.empty()) {
            return true;
        }
        if (request_id == turn) {
            accept();
        }
        const auto& content = update["content"];
        if (kind == "plan") {
            update_plan(update["entries"]);
        } else if (kind == "agent_message_chunk" && content["type"].text == "text") {
            activity("reply", "Writing reply");
            append(streams["reply"], content["text"].text);
        } else if (kind == "agent_thought_chunk" || kind == "tool_call" ||
                   kind == "tool_call_update") {
            if (auto reply = streams.extract("reply"); !reply.empty()) {
                finish(reply.mapped());
            }
            if (kind == "agent_thought_chunk") {
                activity({}, {});
                return true;
            }
            const auto& title = update["title"].text;
            const auto& status = update["status"].text;
            const auto& id = update["toolCallId"].text;
            if (id.empty() || id.size() > 256) {
                return fail();
            }
            // ACP can send the kind, location and outcome in three different updates.
            if (tools.size() < 64 || tools.count(id)) {
                auto& tool = tools[id];
                if (!update["kind"].text.empty()) {
                    tool.kind = brief(update["kind"].text);
                }
                const auto& locations = update["locations"].items;
                if (!locations.empty()) {
                    tool.path = tool_path(locations.front()["path"].text);
                }
                for (const auto& block : content.items) {
                    if (block["type"].text == "diff" && !block["path"].text.empty()) {
                        tool.kind = "edit";
                        tool.path = tool_path(block["path"].text);
                        break;
                    }
                }
            }
            if (status == "completed" || status == "failed") {
                if (active_item == id || active_item == "reply") {
                    activity({}, {});
                }
                tool_result(id, update, "", title);
            } else {
                start_tool(id, "Running", title);
            }
        }
        return true;
    }

    bool response(const Value& message) {
        if (acp) {
            return acp_response(message);
        }
        const auto id = message["id"].raw;
        const auto& result = message["result"];
        if (!limits_id.empty() && id == limits_id) {
            limits_id.clear();
            if (result["rateLimits"].is('{')) {
                update_limits(result["rateLimits"]);
            }
            return true;
        }
        if (id == interrupt_id) {
            if (!message["error"].raw.empty()) {
                cancelling = false;
                notice("The harness did not accept the interrupt.");
            }
            interrupt_id.clear();
            return true;
        }
        if (id != request_id) {
            return true;
        }
        if (!result.is('{')) {
            if (request == "turn/steer" || request == "turn/start") {
                reject();
                notice("The harness rejected the message.");
                return true;
            }
            return fail();
        }
        const std::string model_override = model.empty() ? "" : ",\"model\":" + quote(model);
        if (request == "initialize") {
            if (!send(R"({"method":"initialized","params":{}})")) {
                return false;
            }
            if (!resume_id.empty()) {
                return rpc("thread/read",
                           "{\"threadId\":" + quote(resume_id) + ",\"includeTurns\":false}");
            }
            return rpc("thread/start", "{\"cwd\":" + quote(directory) + model_override + "}");
        }
        if (request == "thread/read" || request == "thread/resume" || request == "thread/start") {
            const auto& info = result["thread"];
            const auto& id = info["id"].text;
            const auto& cwd = info["cwd"].text;
            if (id.empty() || id.size() > 256 || (!resume_id.empty() && id != resume_id)) {
                return fail();
            }
            if ((!resume_id.empty() || !cwd.empty()) && !same_directory(cwd)) {
                notice("The session uses a different directory. cjsh did not send your message.");
                return fail();
            }
            if (request == "thread/read") {
                return rpc("thread/resume", "{\"threadId\":" + quote(id) +
                                                ",\"excludeTurns\":true" + model_override + "}");
            }
            if (!model.empty() && model != result["model"].text) {
                notice("The harness did not select the requested model.");
                return fail();
            }
            model = result["model"].text.substr(0, 256);
            effort = brief(result["reasoningEffort"].text);
            if (request == "thread/resume") {
                notice("Resumed the saved thread without replaying its transcript.");
            }
            thread = id;
            // Read the initial limits once. The turn does not wait for the account response.
            if (primary.empty() && secondary.empty()) {
                limits_id = std::to_string(++sequence);
                if (!send("{\"id\":" + limits_id + ",\"method\":\"account/rateLimits/read\"}")) {
                    return false;
                }
            }
            return prompt();
        }
        if (request == "turn/start") {
            turn = result["turn"]["id"].text;
            if (turn.empty() || turn.size() > 256) {
                return fail();
            }
        } else if (request == "turn/steer" && (turn.empty() || result["turnId"].text != turn)) {
            reject();
            notice("The turn ended before the harness accepted the message.");
            return true;
        }
        accept();
        return true;
    }

    bool answer(const Review& review, const std::string& result) {
        return send("{\"id\":" + review.id + ",\"result\":" + result + "}");
    }

    bool requested(const Value& message) {
        const auto& id = message["id"];
        if (id.raw.size() > 256 ||
            (!id.is('"') && id.raw.find_first_not_of("-0123456789") != std::string_view::npos)) {
            return fail();
        }
        const auto& params = message["params"];
        const auto it = changes.find(params["itemId"].text);
        if (params.raw.size() > max_line) {
            return fail();
        }
        Review review;
        if (acp && message["method"].text == "session/request_permission") {
            review = acp_review(params, directory);
        } else if (!acp) {
            review = codex_review(message["method"].text, params, directory,
                                  it == changes.end() ? "" : it->second);
        }
        review.id = request_key(id);
        if (review.cancel.empty()) {
            line("cjsh declined an unsupported request.");
            return send("{\"id\":" + review.id +
                        R"(,"error":{"code":-32601,"message":"Unsupported request"}})");
        }
        const bool matches =
            acp ? params["sessionId"].text == thread
                : params["turnId"].text == turn && params["threadId"].text == thread;
        if (turn.empty() || cancelling || !matches || review.choices.empty() ||
            review.summary.size() > max_line / 2) {
            line("cjsh cancelled an unsupported or stale request.");
            return answer(review, review.cancel);
        }
        if (pending.size() >= 32 ||
            std::any_of(pending.begin(), pending.end(),
                        [&](const Review& existing) { return existing.id == review.id; })) {
            return fail();
        }
        if (acp && request_id == turn) {
            accept();
        }
        review.serial = ++review_serial;
        review.summary =
            prompt::caret_notation("Request " + review.id + " " + review.summary, false);
        pending.push_back(std::move(review));
        return true;
    }

    bool patch(const std::string& id, const Value& records, const Value* completed = nullptr) {
        if (changes.size() >= 64 && !changes.count(id)) {
            return fail();
        }
        // A confirmation applies only to the version that the user reviewed.
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->patch_id != id) {
                ++it;
                continue;
            }
            if (!answer(*it, it->cancel)) {
                return false;
            }
            line("The patch changed. cjsh cancelled the earlier request.");
            it = pending.erase(it);
        }
        std::string paths;
        std::string preview_diff;
        bool show_preview = true;
        for (const auto& change : records.items) {
            if (change["path"].text.empty()) {
                return fail();
            }
            paths += quote(change["path"].text) + " ";
            if (paths.size() > max_line / 2) {
                return fail();
            }
            if (!completed && show_preview) {
                const auto& diff = change["diff"].text;
                show_preview = !diff.empty() && diff.size() < 4096;
                if (show_preview) {
                    preview_diff += quote(change["path"].text) + " " + quote(diff) + " ";
                    show_preview = preview_diff.size() < 4096;
                }
            }
        }
        if (completed) {
            if (!records.items.empty()) {
                const auto& first = records.items.front();
                const auto& kind = first["kind"]["type"].text;
                std::string target = tool_path(first["path"].text);
                if (records.items.size() > 1) {
                    target += " (+" + std::to_string(records.items.size() - 1) + " more)";
                }
                tool_result(id, *completed,
                            kind == "add"      ? "Added"
                            : kind == "delete" ? "Deleted"
                                               : "Edited",
                            target);
            }
            changes.erase(id);
        } else {
            if (!paths.empty()) {
                paths = show_preview ? preview_diff : paths + "cjsh omitted the patch preview.";
            }
            changes[id] = std::move(paths);
        }
        return true;
    }

    void command_result(const std::string& id, const Value& item) {
        const auto& actions = item["commandActions"].items;
        if (actions.size() == 1) {
            const auto& entry = actions.front();
            const auto& kind = entry["type"].text;
            if (kind == "read" && !entry["name"].text.empty()) {
                return tool_result(id, item, "Read", entry["name"].text);
            }
            if (kind == "listFiles" && !entry["path"].text.empty()) {
                return tool_result(id, item, "Listed", entry["path"].text);
            }
            if (kind == "search" && !entry["query"].text.empty()) {
                return tool_result(id, item, "Searched for", entry["query"].text);
            }
            if (!entry["command"].text.empty()) {
                return tool_result(id, item, "Ran", entry["command"].text);
            }
        }
        tool_result(id, item, "Ran", item["command"].text);
    }

    bool event(const std::string& method, const Value& params) {
        if (acp && method == "session/update") {
            return acp_event(params);
        }
        if (!acp && method == "account/rateLimits/updated") {
            update_limits(params["rateLimits"]);
            return true;
        }
        if (!acp && (thread.empty() || params["threadId"].text != thread)) {
            return true;
        }
        if ((acp && method == "$/cancel_request") || (!acp && method == "serverRequest/resolved")) {
            const auto id = request_key(params["requestId"]);
            auto it = std::find_if(pending.begin(), pending.end(),
                                   [&](const Review& review) { return review.id == id; });
            if (it != pending.end()) {
                pending.erase(it);
            }
            return true;
        }
        if (acp) {
            return true;
        }
        if (method == "thread/settings/updated") {
            const auto& settings = params["threadSettings"];
            if (!settings["model"].text.empty()) {
                model = brief(settings["model"].text);
            }
            effort = brief(settings["effort"].text);
            return true;
        }
        if (method == "turn/completed" && !turn.empty() && params["turn"]["id"].text == turn) {
            finish_turn(params["turn"]["status"].text);
            return true;
        }
        if (turn.empty() || turn != params["turnId"].text) {
            return true;
        }
        if (method == "thread/tokenUsage/updated") {
            const auto count = count_text(params["tokenUsage"]["total"]["totalTokens"]);
            if (!count.empty()) {
                tokens = count;
            }
            return true;
        }
        if (method == "model/rerouted" && !params["toModel"].text.empty()) {
            model = brief(params["toModel"].text);
            return true;
        }
        if (method == "turn/plan/updated") {
            update_plan(params["plan"]);
            return true;
        }
        const auto& item = params["item"];
        const auto& id = method == "item/completed" || method == "item/started"
                             ? item["id"].text
                             : params["itemId"].text;
        if (id.empty() || id.size() > 256) {
            return true;
        }
        const auto& type = item["type"].text;
        if (method == "item/fileChange/patchUpdated") {
            return patch(id, params["changes"]);
        }
        if (method == "item/completed" && active_item == id) {
            activity({}, {});
        }
        if (type == "fileChange") {
            if (method == "item/started" && !item["changes"].items.empty()) {
                activity(id, "Editing", item["changes"].items.front()["path"].text);
            }
            return patch(id, item["changes"], method == "item/completed" ? &item : nullptr);
        }
        if (method == "item/started") {
            if (type == "commandExecution") {
                start_tool(id, "Running", item["command"].text);
            } else if (type == "mcpToolCall" || type == "dynamicToolCall" ||
                       type == "collabAgentToolCall") {
                start_tool(id, "Running", item["tool"].text);
            } else if (type == "webSearch") {
                start_tool(id, "Searching", item["query"].text);
            } else if (type == "reasoning") {
                activity({}, {});
            }
        } else if (method == "item/agentMessage/delta") {
            if (streams.size() >= 64 && !streams.count(id)) {
                return fail();
            }
            auto& stream = streams[id];
            if (active_item != id) {
                stream.prefix.clear();
            }
            activity(id, "Writing reply");
            append(stream, params["delta"].text);
        } else if (method == "item/completed") {
            if (type == "agentMessage") {
                finish(streams[id], item["text"].text);
                streams.erase(id);
            } else if (type == "commandExecution") {
                command_result(id, item);
            } else if (type == "webSearch") {
                tool_result(id, item, "Searched for", item["query"].text);
            } else if (type == "mcpToolCall" || type == "dynamicToolCall" ||
                       type == "collabAgentToolCall") {
                tool_result(id, item, "Ran", item["tool"].text);
            }
        }
        return true;
    }

    bool receive(std::string_view frame) {
        Value message;
        const bool valid = agent_json::Reader(frame).parse(message) && message.is('{');
        std::lock_guard<std::mutex> lock(mutex);
        if (failed) {
            return false;
        }
        bool ok = false;
        if (!valid || (acp && message["jsonrpc"].text != "2.0")) {
            ok = fail();
        } else if (message["method"].is('"')) {
            if (!message["id"].raw.empty()) {
                ok = requested(message);
            } else {
                ok = event(message["method"].text, message["params"]);
            }
        } else if (!message["id"].raw.empty()) {
            ok = response(message);
        } else {
            ok = fail();
        }
        wake_editor();
        return ok;
    }
};

struct EndSession {
    void operator()(Session* session) const {
        if (session->owner == getpid()) {
            session->transport.stop();
            delete session;
        }
    }
};

std::unique_ptr<Session, EndSession> active;

bool owner() {
    return active && active->owner == getpid();
}

}  // namespace

bool running() {
    return owner();
}

bool busy() {
    if (!owner()) {
        return false;
    }
    std::lock_guard<std::mutex> guard(active->mutex);
    return active->busy();
}

bool owns_child(pid_t pid) {
    return owner() && active->transport.owns(pid);
}

void check_child_exit() {
    if (owner()) {
        active->transport.terminate_group();
    }
}

bool submit(Config& config, const std::string& query, const std::string& entry) {
    if (query.size() > max_frame / 2 || !agent_json::valid_utf8(query)) {
        (void)ic_queue_notification(
            "cjsh cannot send this message. Check its size and UTF-8 encoding.");
        return false;
    }
    const bool start = !active;
    if (start) {
        active.reset(new Session(config));
        if (active->directory.empty() || !agent_json::valid_utf8(active->directory) ||
            !active->transport.start(
                config.command, [](std::string_view frame) { return active->receive(frame); })) {
            active.reset();
            (void)ic_queue_notification(
                "cjsh could not start the agent. Check the session command.");
            return false;
        }
    }
    if (!owner()) {
        return false;
    }
    auto& session = *active;
    std::lock_guard<std::mutex> guard(session.mutex);
    if (session.failed || !session.draft.empty()) {
        (void)ic_queue_notification("Review the unsent message or stop this session.");
        return false;
    }
    if (!session.request.empty() || session.cancelling || session.saved_entries.size() >= 16 ||
        (!session.steering && !session.turn.empty())) {
        (void)ic_queue_notification("Agent busy. cjsh kept your draft.");
        return false;
    }
    if (session.turn.empty()) {
        session.started = std::chrono::steady_clock::now();
    }
    session.wake_editor();
    session.query = query;
    session.entry = entry;
    if (start) {
        session.resume_id.swap(config.resume_id);
        if (session.acp) {
            return session.rpc(
                "initialize",
                R"({"protocolVersion":1,"clientCapabilities":{},"clientInfo":{"name":"cjsh","version":"1"}})");
        }
        return session.rpc("initialize",
                           R"({"clientInfo":{"name":"cjsh","title":"cjsh","version":"1"}})");
    }
    return session.prompt();
}

void drain() {
    if (!owner()) {
        return;
    }
    auto& session = *active;
    std::deque<std::string> saved;
    bool failed;
    {
        std::lock_guard<std::mutex> guard(session.mutex);
        session.wake_pending = false;
        failed = session.failed;
        const std::string cwd = working_directory();
        if (cwd != session.previous_directory) {
            session.previous_directory = cwd;
            if (cwd != session.directory) {
                session.notice("Session directory: " + session.directory);
            }
        }
        size_t bytes = 0;
        while (!session.lines.empty() && bytes < 32768) {
            const auto& line = session.lines.front();
            if (!ic_queue_notification(line.c_str())) {
                return;
            }
            session.queued -= line.size();
            bytes += line.size();
            session.lines.pop_front();
        }
        saved.swap(session.saved_entries);
        for (auto& review : session.pending) {
            if (review.announced) {
                continue;
            }
            if (bytes >= 32768) {
                ic_notify_readline();
                break;
            }
            const auto message =
                session.label + review.summary + "  Press " + session.review_key + " to review.";
            review.announced = ic_queue_notification(message.c_str());
            bytes += message.size();
        }
        if (session.lines.empty()) {
            session.omitted = false;
        } else {
            ic_notify_readline();
        }
        session.displayed = session.snapshot();
    }
    for (const auto& entry : saved) {
        record_agent_query(entry);
    }
    if (failed) {
        session.transport.stop();
    }
}

const Display& display() {
    static const Display empty;
    return owner() ? active->displayed : empty;
}

void review() {
    if (!owner()) {
        return;
    }
    auto& session = *active;
    std::unique_lock<std::mutex> guard(session.mutex);
    if (!session.draft.empty() && ic_get_buffer() && !*ic_get_buffer() &&
        ic_set_buffer(session.draft.c_str()) && ic_set_cursor_pos(session.draft.size())) {
        session.draft.clear();
        return;
    }
    if (session.pending.empty()) {
        (void)ic_queue_notification("No request awaits review.");
        return;
    }
    const auto review = session.pending.front();
    const bool confirm = session.armed == review.serial && ic_key_serial() == session.confirm_key;
    session.armed = 0;
    guard.unlock();
    const size_t choice = confirm ? session.confirm_choice : review.select();
    if (choice == 0 || choice > review.choices.size()) {
        return;
    }
    guard.lock();
    if (session.pending.empty() || session.pending.front().serial != review.serial) {
        (void)ic_queue_notification("This request is no longer pending.");
        return;
    }
    const auto& selected = review.choices[choice - 1];
    if (selected.grant && !confirm) {
        const auto summary = review.summary + "\nPress " + session.review_key +
                             " again to confirm " + selected.label + ".";
        if (ic_queue_notification(summary.c_str())) {
            session.armed = review.serial;
            session.confirm_key = ic_key_serial() + 1;
            session.confirm_choice = choice;
        }
        return;
    }
    if (session.answer(review, selected.result)) {
        session.pending.pop_front();
    }
    ic_notify_readline();
}

bool interrupt() {
    if (!owner()) {
        return false;
    }
    auto& session = *active;
    std::lock_guard<std::mutex> guard(session.mutex);
    if (session.turn.empty() || session.failed || session.cancelling) {
        return false;
    }
    session.cancelling = true;
    session.wake_editor();
    session.armed = 0;
    while (!session.pending.empty()) {
        auto review = std::move(session.pending.front());
        session.pending.pop_front();
        if (!session.answer(review, review.cancel)) {
            return false;
        }
    }
    if (session.acp) {
        return session.send("{\"method\":\"session/cancel\",\"params\":{\"sessionId\":" +
                            quote(session.thread) + "}}");
    }
    session.interrupt_id = std::to_string(++session.sequence);
    return session.send("{\"id\":" + session.interrupt_id +
                        ",\"method\":\"turn/interrupt\",\"params\":{\"threadId\":" +
                        quote(session.thread) + ",\"turnId\":" + quote(session.turn) + "}}");
}

void stop() {
    if (owner()) {
        active->transport.stop();
        for (const auto& entry : active->saved_entries) {
            record_agent_query(entry);
        }
        active.reset();
    }
}

std::string status() {
    if (!owner()) {
        return "stopped";
    }
    auto& session = *active;
    std::lock_guard<std::mutex> guard(session.mutex);
    std::string state = session.failed             ? "disconnected"
                        : session.cancelling       ? "interrupting"
                        : !session.turn.empty()    ? "running"
                        : !session.request.empty() ? "starting"
                                                   : "idle";
    const auto stats = session.stats();
    return state + " in " + prompt::caret_notation(session.directory, false) + "  ID " +
           prompt::caret_notation(session.thread, false) + "  Pending " +
           std::to_string(session.pending.size()) + (stats.empty() ? "" : "  " + stats) +
           prompt::caret_notation(session.commands, false);
}

}  // namespace agent_session
