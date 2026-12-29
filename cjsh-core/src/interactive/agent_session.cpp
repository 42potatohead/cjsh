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
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "agent_conversation.h"
#include "agent_history.h"
#include "agent_json.h"
#include "agent_review.h"
#include "agent_text.h"
#include "agent_transport.h"
#include "cjshopt_command.h"
#include "isocline.h"
#include "keycodes.h"
#include "main_loop.h"
#include "prompt.h"
#include "shell.h"
#include "shell_env.h"
#include "status_line.h"

namespace agent_session {
namespace {
struct EndSession {
    void operator()(Session* session) const {
        if (session->owner == getpid()) {
            session->transport.stop();
            delete session;
        }
    }
};

// Only the main thread changes this list.
std::vector<std::unique_ptr<Session, EndSession>> sessions;
const Session* last_speaker{nullptr};
unsigned long uses{0};

// A subshell keeps the shell PID of its parent.
bool main_shell() {
    return shell == nullptr || shell->get_shell_pid() == getpid();
}

// A forked child must not use the sessions of its parent.
std::vector<Session*> running_sessions() {
    std::vector<Session*> result;
    for (const auto& session : sessions) {
        if (session->owner == getpid()) {
            result.push_back(session.get());
        }
    }
    return result;
}

Session* find(const std::string& name) {
    const auto active = running_sessions();
    const auto match = std::find_if(active.begin(), active.end(), [&](const Session* session) {
        return session->config.name == name;
    });
    return match == active.end() ? nullptr : *match;
}

// The caller holds the session lock.
void prepare(Session& session) {
    session.styled_output = status_line::animate_activity();
    session.highlight = config::syntax_highlighting_enabled;
    session.columns = ic_term_columns();
}

void mark_used(Session& session) {
    prepare(session);
    session.last_use = ++uses;
    session.started = std::chrono::steady_clock::now();
    session.wake_editor();
}

Session* start(const Config& options) {
    std::unique_ptr<Session, EndSession> session(new Session(options));
    auto* target = session.get();
    if (target->directory.empty() || !agent_json::valid_utf8(target->directory) ||
        !target->transport.start(
            options.command, [target](std::string_view frame) { return target->receive(frame); })) {
        return nullptr;
    }
    sessions.push_back(std::move(session));
    return target;
}

bool initialize(Session& session) {
    return session.rpc(
        "initialize",
        session.acp
            ? R"({"protocolVersion":1,"clientCapabilities":{},"clientInfo":{"name":"cjsh","version":"1"}})"
            : R"({"clientInfo":{"name":"cjsh","title":"cjsh","version":"1"}})");
}

void close(const Session& session) {
    const auto match = std::find_if(sessions.begin(), sessions.end(),
                                    [&](const auto& item) { return item.get() == &session; });
    (*match)->transport.stop();
    for (const auto& entry : session.saved_entries) {
        record_agent_query(entry);
    }
    if (last_speaker == &session) {
        last_speaker = nullptr;
    }
    (void)sessions.erase(match);
}

bool cancel(Session& session) {
    std::lock_guard<std::mutex> guard(session.mutex);
    if (!session.busy() || session.cancelling) {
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
    // During startup, the session keeps the message as a draft when the server answers.
    return session.turn.empty() || session.cancel_turn();
}

// Return the busy session that the user used last.
Session* interrupt_target() {
    Session* target = nullptr;
    for (auto* session : running_sessions()) {
        std::lock_guard<std::mutex> guard(session->mutex);
        if (session->busy() && !session->cancelling &&
            (target == nullptr || session->last_use > target->last_use)) {
            target = session;
        }
    }
    return target;
}

std::string review_text(const Session& session, const Review& review) {
    std::string text = session.speaker() + " " + agent_text::escape(review.summary);
    std::string_view detail(review.detail);
    while (!detail.empty()) {
        const size_t end = std::min(detail.find('\n'), detail.size());
        const auto row = prompt::caret_notation(detail.substr(0, end), false);
        const char first = row.empty() ? ' ' : row.front();
        text += "\n    " + session.style(first == '+'   ? "cjsh-agent-success"
                                         : first == '-' ? "cjsh-agent-failure"
                                         : first == '@' ? "cjsh-agent-marker"
                                         : first == '"' ? "cjsh-agent-strong"
                                                        : "",
                                         row);
        detail.remove_prefix(std::min(end + 1, detail.size()));
    }
    return text + (review.detail.empty() ? "  " : "\n    ");
}

// Send the queued output of one session to the editor. The caller holds the session lock.
bool drain_lines(Session& session, bool several) {
    size_t bytes = 0;
    if (several && last_speaker != &session && !session.lines.empty() &&
        session.lines.front().rfind(session.speaker(), 0) != 0 &&
        !ic_queue_styled_notification(session.speaker().c_str())) {
        return false;
    }
    while (!session.lines.empty() && bytes < 32768) {
        const auto& line = session.lines.front();
        if (!ic_queue_styled_notification(line.c_str())) {
            return false;
        }
        last_speaker = &session;
        session.queued -= line.size();
        bytes += line.size();
        session.lines.pop_front();
    }
    for (auto& review : session.pending) {
        if (review.announced) {
            continue;
        }
        if (bytes >= 32768) {
            ic_notify_readline();
            break;
        }
        const auto message = review_text(session, review) + "Press " +
                             agent_text::escape(session.review_key) + " to review.";
        review.announced = ic_queue_styled_notification(message.c_str());
        bytes += message.size();
        last_speaker = &session;
    }
    return true;
}

// Open the picker now if the user is not typing.
void offer_choice(Session& session) {
    if (!session.choosing || session.offered) {
        return;
    }
    session.offered = true;
    ic_keycode_t key = IC_KEY_NONE;
    const char* input = ic_get_buffer();
    if (input == nullptr || *input != '\0' ||
        !ic_parse_key_spec(session.review_key.c_str(), &key) || has_custom_keybinding(key) ||
        !ic_push_key_event(key)) {
        session.notice("Press " + session.review_key + " to choose a saved session.");
    }
}

void answer_review(Session& session) {
    std::unique_lock<std::mutex> guard(session.mutex);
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
        const auto text =
            review_text(session, review) + "Press " +
            agent_text::escape(session.review_key + " again to confirm " + selected.label + ".");
        if (ic_queue_styled_notification(text.c_str())) {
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

void choose_session(Session& session) {
    std::unique_lock<std::mutex> guard(session.mutex);
    session.choosing = false;
    auto saved = std::exchange(session.saved, {});
    const auto current = session.thread;
    guard.unlock();
    const auto selected = choose(std::move(saved), current);
    if (!selected || selected->id == current) {
        return;
    }
    guard.lock();
    if (!session.failed && current.empty()) {
        session.resume_id = selected->id;
        session.saved_title = selected->title;
        mark_used(session);
        (void)session.restore();
        return;
    }
    guard.unlock();
    // One server process keeps one conversation, so start another process for this one.
    Config options = session.config;
    const auto error = resume(options, selected->id);
    if (!error.empty()) {
        (void)ic_queue_notification(error.c_str());
    }
}

}  // namespace

bool running(const std::string& name) {
    return name.empty() ? !running_sessions().empty() : find(name) != nullptr;
}

bool busy() {
    const auto active = running_sessions();
    return std::any_of(active.begin(), active.end(), [](Session* session) {
        std::lock_guard<std::mutex> guard(session->mutex);
        return session->busy();
    });
}

bool owns_child(pid_t pid) {
    const auto active = running_sessions();
    return std::any_of(active.begin(), active.end(),
                       [&](const Session* session) { return session->transport.owns(pid); });
}

void check_child_exit() {
    for (const auto* session : running_sessions()) {
        session->transport.terminate_group();
    }
}

bool submit(Config& options, const std::string& query, const std::string& entry) {
    if (query.size() > max_frame / 2 || !agent_json::valid_utf8(query)) {
        (void)ic_queue_notification(
            "cjsh cannot send this message. Check its size and UTF-8 encoding.");
        return false;
    }
    auto* session = find(options.name);
    const bool fresh = session == nullptr;
    if (fresh) {
        session = main_shell() ? start(options) : nullptr;
        if (session == nullptr) {
            (void)ic_queue_notification(
                "cjsh could not start the agent. Check the session command.");
            return false;
        }
    }
    std::lock_guard<std::mutex> guard(session->mutex);
    if (session->failed || !session->draft.empty()) {
        (void)ic_queue_notification("Review the unsent message or stop this session.");
        return false;
    }
    if (!session->request.empty() || session->cancelling || session->saved_entries.size() >= 16 ||
        (!session->steering && !session->turn.empty())) {
        (void)ic_queue_notification("Agent busy. cjsh kept your draft.");
        return false;
    }
    const auto started = session->started;
    mark_used(*session);
    if (!session->turn.empty()) {
        session->started = started;
    }
    // The next reply can follow a message to another session, so it needs a name again.
    last_speaker = nullptr;
    session->choosing = false;
    session->query = query;
    session->entry = entry;
    if (fresh) {
        session->resume_id.swap(options.resume_id);
        return initialize(*session);
    }
    return session->thread.empty() ? session->open() : session->prompt();
}

std::string resume(Config& options, const std::string& id) {
    if (!main_shell()) {
        return "Resume a session from the interactive shell.";
    }
    options.resume_id.clear();
    const auto* previous = find(options.name);
    if (auto* session = find(options.name)) {
        std::lock_guard<std::mutex> guard(session->mutex);
        if (session->busy()) {
            return "Interrupt or finish the current turn before you resume a session.";
        }
        if (!session->draft.empty()) {
            return "Press " + session->review_key + " to recover your unsent message first.";
        }
        if (!session->failed && session->directory != working_directory()) {
            return "The session uses another directory. Stop it before you resume a session.";
        }
        if (!session->failed && id.empty()) {
            mark_used(*session);
            session->saved.clear();
            session->last_cursor.clear();
            session->choosing = false;
            session->listing = true;
            (void)(session->can_list() && session->list());
            return {};
        }
    }
    auto* session = start(options);
    if (session == nullptr) {
        return "cjsh could not start the agent. Check the session command.";
    }
    if (previous != nullptr) {
        close(*previous);
    }
    std::lock_guard<std::mutex> guard(session->mutex);
    mark_used(*session);
    session->resume_id = id;
    session->listing = id.empty();
    (void)initialize(*session);
    return {};
}

void drain() {
    std::vector<std::string> entries;
    const auto active = running_sessions();
    for (auto* session : active) {
        bool failed;
        {
            std::lock_guard<std::mutex> guard(session->mutex);
            prepare(*session);
            session->wake_pending = false;
            failed = session->failed;
            const std::string cwd = working_directory();
            if (cwd != session->previous_directory) {
                session->previous_directory = cwd;
                if (cwd != session->directory) {
                    session->notice("Session directory: " + session->directory);
                }
            }
            offer_choice(*session);
            if (drain_lines(*session, active.size() > 1)) {
                for (auto& entry : session->saved_entries) {
                    entries.push_back(std::move(entry));
                }
                session->saved_entries.clear();
            }
            if (session->lines.empty()) {
                session->omitted = false;
            } else {
                ic_notify_readline();
            }
        }
        if (failed) {
            session->transport.stop();
        }
    }
    for (const auto& entry : entries) {
        record_agent_query(entry);
    }
}

std::vector<Display> displays() {
    std::vector<Display> rows;
    const auto active = running_sessions();
    const auto* target = interrupt_target();
    for (auto* session : active) {
        std::lock_guard<std::mutex> guard(session->mutex);
        auto row = session->snapshot();
        row.interruptible = session == target;
        if (active.size() == 1) {
            row.name.clear();
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

void review(const std::vector<std::string>& names) {
    Session* confirmed = nullptr;
    Session* drafted = nullptr;
    Session* choosing = nullptr;
    Session* waiting = nullptr;
    unsigned oldest = 0;
    for (const auto& name : names) {
        auto* session = find(name);
        if (session == nullptr) {
            continue;
        }
        std::lock_guard<std::mutex> guard(session->mutex);
        if (session->choosing) {
            choosing = session;
        }
        if (!session->draft.empty() &&
            (drafted == nullptr || session->last_use > drafted->last_use)) {
            drafted = session;
        }
        if (session->pending.empty()) {
            continue;
        }
        const unsigned serial = session->pending.front().serial;
        if (session->armed == serial && ic_key_serial() == session->confirm_key) {
            confirmed = session;
        }
        if (waiting == nullptr || serial < oldest) {
            waiting = session;
            oldest = serial;
        }
    }
    if (confirmed != nullptr) {
        answer_review(*confirmed);
        return;
    }
    const char* input = ic_get_buffer();
    if (drafted != nullptr && input != nullptr && *input == '\0') {
        std::unique_lock<std::mutex> guard(drafted->mutex);
        const auto draft = drafted->draft;
        guard.unlock();
        // The editor can read the session state while it draws the draft.
        if (ic_set_buffer(draft.c_str()) && ic_set_cursor_pos(draft.size())) {
            guard.lock();
            drafted->draft.clear();
            return;
        }
    }
    if (choosing != nullptr) {
        choose_session(*choosing);
    } else if (waiting != nullptr) {
        answer_review(*waiting);
    } else {
        (void)ic_queue_notification("No request awaits review.");
    }
}

bool interrupt(const std::string& name) {
    bool sent = false;
    for (auto* session : running_sessions()) {
        if (name.empty() || session->config.name == name) {
            sent = cancel(*session) || sent;
        }
    }
    return sent;
}

bool interrupt_recent() {
    if (auto* target = interrupt_target()) {
        return cancel(*target);
    }
    if (busy()) {
        (void)ic_queue_notification(
            "The harness has not confirmed the interrupt. Use 'cjshopt agent-mode stop' to end the "
            "session.");
    }
    return false;
}

void stop(const std::string& name) {
    for (const auto* session : running_sessions()) {
        if (name.empty() || session->config.name == name) {
            close(*session);
        }
    }
}

std::string recent(const std::vector<std::string>& names) {
    const Session* target = nullptr;
    for (const auto& name : names) {
        const auto* session = find(name);
        if (session != nullptr && (target == nullptr || session->last_use > target->last_use)) {
            target = session;
        }
    }
    return target == nullptr ? "" : target->config.name;
}

std::string status(const std::string& name) {
    auto* target = find(name);
    if (target == nullptr) {
        return "stopped";
    }
    auto& session = *target;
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
