/*
  tree_executor.cpp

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

#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "builtin.h"
#include "cjsh_filesystem.h"
#include "control_flow.h"
#include "declare_command.h"
#include "error_out.h"
#include "exec.h"
#include "expansion_engine.h"
#include "flags.h"
#include "function_ref.h"
#include "grammar_rules.h"
#include "interpreter.h"
#include "interpreter_error.h"
#include "interpreter_utils.h"
#include "numeric_utils.h"
#include "parameter_utils.h"
#include "parser.h"
#include "parser_utils.h"
#include "pipeline_status_utils.h"
#include "pipeline_timer.h"
#include "prompt.h"
#include "quote_info.h"
#include "readonly_command.h"
#include "shell.h"
#include "shell_dialect.h"
#include "shell_env.h"
#include "signal_handler.h"
#include "string_utils.h"
#include "syntax_parser.h"
#include "syntax_printer.h"
#include "syntax_tree.h"
#include "trap_command.h"
#include "tree_executor_internal.h"
#include "variable_manager.h"
#include "word_scanner.h"

using namespace cjsh::tree_detail;

namespace {

std::optional<std::string> home_of_prefix(std::string_view prefix);
std::optional<syntax::Word> expand_assignment_word_tildes(const syntax::Word& word,
                                                          std::string_view source);
size_t operand_prefix(const syntax::Word& word, std::string_view source);

// Remove leading tabs for <<- and join continued lines in unquoted bodies.
std::string here_document_body(std::string_view source, const syntax::HereDocument& document) {
    std::string body;
    std::string_view rest =
        source.substr(document.body.begin, document.body.end - document.body.begin);
    bool joined = false;  // a line continuation joined this line to the last one
    while (!rest.empty()) {
        const size_t newline = rest.find('\n');
        std::string_view line = rest.substr(0, newline);
        const bool has_newline = newline != std::string_view::npos;
        rest.remove_prefix(line.size() + (has_newline ? 1 : 0));
        if (document.strip_tabs && !joined) {
            line.remove_prefix(std::min(line.find_first_not_of('\t'), line.size()));
        }
        size_t backslashes = 0;
        while (!document.quoted && backslashes < line.size() &&
               line[line.size() - backslashes - 1] == '\\') {
            ++backslashes;
        }
        joined = has_newline && backslashes % 2 == 1;
        if (joined) {
            line.remove_suffix(1);
        }
        body.append(line);
        // Bash also terminates the last body line at EOF unless a backslash escapes the newline.
        if (backslashes % 2 == 0) {
            body.push_back('\n');
        }
    }
    return body;
}

// These commands apply errexit and ERR while executing their bodies.
bool body_checks_status(syntax::CommandKind kind) {
    return kind != syntax::CommandKind::Simple && kind != syntax::CommandKind::Subshell &&
           kind != syntax::CommandKind::Test && kind != syntax::CommandKind::Arithmetic;
}

// Return the alias of an unquoted command name.
const std::string* command_alias(const syntax::Command& command, std::string_view source) {
    const auto& aliases = shell->get_aliases();
    if (aliases.empty() || command.kind != syntax::CommandKind::Simple || command.words.empty()) {
        return nullptr;
    }
    // Line continuations split a literal word into parts. A word with a quote is
    // never an alias name.
    std::string name;
    for (const auto& part : command.words.front().parts) {
        if (part.kind != syntax::WordPartKind::Literal) {
            return nullptr;
        }
        name.append(source.substr(part.span.begin, part.span.end - part.span.begin));
    }
    const auto alias = aliases.find(name);
    return alias == aliases.end() ? nullptr : &alias->second;
}

// A backquote body and a here-document body are copies of a part of their source text. When
// the aliases of the source text are expanded, the aliases of the copy are expanded, too.
class ExpandedAliasCopy {
   public:
    ExpandedAliasCopy(const char*& expanded_source, std::string_view source, std::string_view copy)
        : expanded_source_(expanded_source), previous_(expanded_source) {
        if (!copy.empty() && source.data() == expanded_source) {
            expanded_source_ = copy.data();
        }
    }
    ~ExpandedAliasCopy() {
        expanded_source_ = previous_;
    }
    ExpandedAliasCopy(const ExpandedAliasCopy&) = delete;
    ExpandedAliasCopy& operator=(const ExpandedAliasCopy&) = delete;

   private:
    const char*& expanded_source_;
    const char* previous_;
};

// The terminator of a list item that runs in the background: &, &^, or &^!.
std::string_view background_terminator(const syntax::ListItem& item, std::string_view source) {
    if (item.span.end <= item.and_or.span.end) {
        return {};
    }
    std::string_view rest =
        source.substr(item.and_or.span.end, item.span.end - item.and_or.span.end);
    if (rest.find('&') == std::string_view::npos) {
        return {};
    }
    for (const std::string_view op : {"&^!", "&^", "&"}) {
        if (rest.find(op) != std::string_view::npos) {
            return op;
        }
    }
    return {};
}

bool part_has_process_substitution(const syntax::WordPart& part) {
    return part.kind == syntax::WordPartKind::ProcessSubstitution ||
           std::any_of(part.parts().begin(), part.parts().end(), part_has_process_substitution);
}

bool word_has_process_substitution(const syntax::Word& word) {
    return std::any_of(word.parts.begin(), word.parts.end(), part_has_process_substitution);
}

bool pipeline_has_process_substitution(const syntax::Pipeline& pipeline) {
    for (const auto& command : pipeline.commands) {
        if (std::any_of(command.assignments.begin(), command.assignments.end(),
                        word_has_process_substitution) ||
            std::any_of(command.words.begin(), command.words.end(),
                        word_has_process_substitution) ||
            std::any_of(command.redirections.begin(), command.redirections.end(),
                        [](const syntax::Redirection& redirection) {
                            return word_has_process_substitution(redirection.target);
                        })) {
            return true;
        }
    }
    return false;
}

bool is_fast_standalone_builtin(std::string_view name) {
    if (name.empty() || name.size() > 8) {
        return false;
    }
    switch (name[0]) {
        case '[':
            return name.size() == 1;
        case ':':
            return name.size() == 1;
        case 'e':
            return name == "echo";
        case 't':
            return name == "test" || name == "true";
        case 'f':
            return name == "false";
        case 'b':
            return name == "break";
        case 'c':
            return name == "continue";
        case 'r':
            return name == "return";
        case 'p':
            return name == "printf";
        default:
            return false;
    }
}

}  // namespace

namespace cjsh::tree_detail {

CommandRedirectionType tree_redirection_type(const syntax::Redirection& redirect) {
    using Type = CommandRedirectionType;
    if (redirect.here_document) {
        return Type::HereDoc;
    }
    const int fd = redirect.fd;
    if (redirect.op == "<") {
        return fd == -1 || fd == STDIN_FILENO ? Type::Input : Type::FdInput;
    }
    if (redirect.op == ">") {
        return fd == -1 || fd == STDOUT_FILENO ? Type::Output
               : fd == STDERR_FILENO           ? Type::StderrOutput
                                               : Type::FdOutput;
    }
    if (redirect.op == ">>" || redirect.op == "&>>") {
        return Type::Append;
    }
    if (redirect.op == ">>|" || redirect.op == "&>>|") {
        return Type::ForceAppend;
    }
    if (redirect.op == ">|" || redirect.op == "&>|") {
        return Type::ForceOutput;
    }
    if (redirect.op == "<>") {
        return Type::ReadWrite;
    }
    if (redirect.op == "&>") {
        return Type::BothOutput;
    }
    if (redirect.op == "<<<") {
        return Type::HereString;
    }
    if (redirect.op == ">&" || redirect.op == "<&") {
        return Type::Duplicate;
    }
    throw InterpreterError("unsupported redirection: " + redirect.op);
}

std::optional<PosixTreeIssue> posix_pipeline_issue(const syntax::Pipeline& pipeline,
                                                   std::string_view source, bool check_execution,
                                                   bool check_builtins) {
    const auto check_part = [&](const auto& self, const syntax::WordPart& part,
                                bool allow_runtime) -> std::optional<PosixTreeIssue> {
        if (part.kind == syntax::WordPartKind::Literal) {
            return std::nullopt;
        }
        const auto part_text = source.substr(part.span.begin, part.span.end - part.span.begin);
        if (part.kind == syntax::WordPartKind::Parameter &&
            parameter_open_brace(part_text) != std::string_view::npos &&
            !posix_parameter_supported(parameter_name(part_text)) &&
            (allow_runtime || part_text.find('[') == std::string_view::npos ||
             part_text[part_text.size() - 2] != ']')) {
            return PosixTreeIssue{"POSIX014", "Parameter expansion is disabled in POSIX mode"};
        }
        if (part.kind == syntax::WordPartKind::ProcessSubstitution) {
            return PosixTreeIssue{"POSIX003", "Process substitution is disabled in POSIX mode"};
        }
        if (part.kind == syntax::WordPartKind::ArrayLiteral) {
            return PosixTreeIssue{"POSIX005", "Arrays are disabled in POSIX mode"};
        }
        for (const auto& child : part.parts()) {
            if (const auto issue = self(self, child, allow_runtime)) {
                return issue;
            }
        }
        if (const auto* substitution = std::get_if<syntax::WordPart::Substitution>(&part.payload)) {
            const auto body_source = part.kind == syntax::WordPartKind::Backquote
                                         ? std::string_view(substitution->text)
                                         : source;
            if (const auto issue = posix_tree_issue(*substitution->body, body_source, false)) {
                return issue;
            }
        }
        return std::nullopt;
    };
    const auto check_word = [&](const syntax::Word& word,
                                bool allow_runtime) -> std::optional<PosixTreeIssue> {
        for (const auto& part : word.parts) {
            if (auto issue = check_part(check_part, part, allow_runtime)) {
                return issue;
            }
        }
        return std::nullopt;
    };
    const auto check_command = [&](const auto& self, const syntax::Command& command,
                                   bool allow_runtime) -> std::optional<PosixTreeIssue> {
        switch (command.kind) {
            case syntax::CommandKind::Test:
                return PosixTreeIssue{"POSIX001", "'[[' conditionals are disabled in POSIX mode"};
            case syntax::CommandKind::Arithmetic:
            case syntax::CommandKind::ArithmeticFor:
                return PosixTreeIssue{
                    "POSIX015", "Arithmetic commands and C-style loops are disabled in POSIX mode"};
            case syntax::CommandKind::Select:
                return PosixTreeIssue{"POSIX016", "'select' is disabled in POSIX mode"};
            default:
                break;
        }

        const auto text = source.substr(command.span.begin, command.span.end - command.span.begin);
        if (command.kind == syntax::CommandKind::Function && text.substr(0, 8) == "function" &&
            text.size() > 8 && std::isspace(static_cast<unsigned char>(text[8]))) {
            return PosixTreeIssue{"POSIX002", "The 'function' keyword is disabled in POSIX mode"};
        }
        if (check_builtins && allow_runtime && command.kind == syntax::CommandKind::Simple &&
            !command.words.empty()) {
            const auto word =
                source.substr(command.words.front().span.begin,
                              command.words.front().span.end - command.words.front().span.begin);
            if (word == "source") {
                return PosixTreeIssue{"POSIX009", "'source' is disabled in POSIX mode"};
            }
            if (word == "local" && command.words.size() > 1) {
                const auto span = command.words[1].span;
                if (config::rejects_local_option(
                        config::shell_dialect(),
                        source.substr(span.begin, span.end - span.begin))) {
                    return PosixTreeIssue{"POSIX010", "'local' options are disabled in POSIX mode"};
                }
            }
            if (word == "declare" || word == "typeset") {
                return PosixTreeIssue{"POSIX011",
                                      "'" + std::string(word) + "' is disabled in POSIX mode"};
            }
        }
        for (const auto& redirection : command.redirections) {
            if (redirection.op == "<<<") {
                return PosixTreeIssue{"POSIX004", "Here-strings are disabled in POSIX mode"};
            }
            if (redirection.op.rfind("&>", 0) == 0) {
                return PosixTreeIssue{"POSIX008", "'&>' redirections are disabled in POSIX mode"};
            }
            if (const auto issue = check_word(redirection.target, allow_runtime)) {
                return issue;
            }
        }
        for (const auto& word : command.assignments) {
            if (const auto issue = check_word(word, allow_runtime)) {
                return issue;
            }
        }
        for (const auto& word : command.words) {
            if (const auto issue = check_word(word, allow_runtime)) {
                return issue;
            }
        }
        for (const auto& item : command.items) {
            if (item.terminator == ";;&") {
                return PosixTreeIssue{"POSIX013",
                                      "case pattern continuation (;;&) is disabled in POSIX mode"};
            }
            if (item.body) {
                if (const auto issue = posix_tree_issue(*item.body, source, false)) {
                    return issue;
                }
            }
        }
        for (const auto& child : command.children) {
            if (const auto issue = self(self, child, false)) {
                return issue;
            }
        }
        for (const auto& nested : command.lists) {
            if (const auto issue = posix_tree_issue(nested, source, false)) {
                return issue;
            }
        }
        return std::nullopt;
    };

    if (pipeline.auto_background != syntax::AutoBackground::None) {
        return PosixTreeIssue{"POSIX012",
                              "'&^' auto-background operators are disabled in POSIX mode"};
    }
    if (std::find(pipeline.operators.begin(), pipeline.operators.end(), "|&") !=
        pipeline.operators.end()) {
        return PosixTreeIssue{"POSIX007", "'|&' pipelines are disabled in POSIX mode"};
    }
    for (const auto& command : pipeline.commands) {
        if (const auto issue = check_command(check_command, command, check_execution)) {
            return issue;
        }
    }
    return std::nullopt;
}

std::optional<PosixTreeIssue> posix_tree_issue(const syntax::List& list, std::string_view source,
                                               bool check_execution) {
    for (const auto& item : list.items) {
        if (background_terminator(item, source).size() > 1) {
            return PosixTreeIssue{"POSIX012",
                                  "'&^' auto-background operators are disabled in POSIX mode"};
        }
        for (const auto& pipeline : item.and_or.pipelines) {
            if (auto issue = posix_pipeline_issue(pipeline, source, check_execution)) {
                return issue;
            }
        }
    }
    return std::nullopt;
}

}  // namespace cjsh::tree_detail

namespace {

bool parse_fast_signed_decimal(std::string_view text, long long& out) {
    const size_t len = text.size();
    if (len == 0) {
        return false;
    }
    size_t pos = 0;
    bool negative = false;
    if (text[0] == '-') {
        negative = true;
        pos = 1;
        if (pos == len) {
            return false;
        }
    }
    const size_t digits = len - pos;
    if (digits > 18) {
        return false;
    }
    long long value = 0;
    for (size_t i = pos; i < len; ++i) {
        const char ch = text[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        value = value * 10 + (ch - '0');
    }
    out = negative ? -value : value;
    return true;
}

bool declaration_utility(std::string_view name);

}  // namespace

int ShellScriptInterpreter::execute_tree_list(
    const syntax::List& list, std::string_view source, size_t begin, size_t line,
    bool source_command, std::optional<config::ShellDialect>* checked_dialect) {
    const auto dialect = config::shell_dialect();
    if (config::uses_posix_grammar(dialect) && !skip_validation_mode &&
        (!checked_dialect || *checked_dialect != dialect)) {
        if (const auto issue = posix_tree_issue(list, source, false)) {
            print_error(
                {ErrorType::SYNTAX_ERROR, "", "[" + issue->code + "] " + issue->message, {}});
            return stop_input(block_depth() == 1 ? cjsh_env::script_error_exit(2)
                                                 : cjsh_env::posix_error_exit(2));
        }
        if (checked_dialect) {
            *checked_dialect = dialect;
        }
    }
    // The line of the source offset counted, for error line numbers.
    size_t counted = begin;
    const auto line_at = [&](size_t offset) {
        if (offset > counted) {
            line += count_lines(source, counted, offset);
            counted = offset;
        }
        return line;
    };

    const bool list_tail = std::exchange(subshell_tail_exec_allowed_, false);
    int last_code = 0;
    for (size_t item_idx = 0; item_idx < list.items.size(); ++item_idx) {
        const auto& item = list.items[item_idx];
        const std::string_view item_terminator = background_terminator(item, source);
        const bool is_last_item = (item_idx + 1 == list.items.size()) && item_terminator.empty();
        // A background and-or list runs as one job.
        std::optional<syntax::AndOr> background;
        const bool background_pipeline_with_process_substitution =
            item_terminator == "&" && item.and_or.pipelines.size() == 1 &&
            pipeline_has_process_substitution(item.and_or.pipelines.front());
        if (!item_terminator.empty() &&
            (item.and_or.pipelines.size() > 1 || item.and_or.pipelines.front().timed ||
             background_pipeline_with_process_substitution)) {
            auto& pipeline = background.emplace().pipelines.emplace_back();
            pipeline.span = item.and_or.span;
            auto& group = pipeline.commands.emplace_back();
            group.kind = syntax::CommandKind::Group;
            group.span = pipeline.span;
            auto& body = group.lists.emplace_back();
            body.span = group.span;
            body.items.push_back(item);
            body.items.back().span = group.span;
            body.items.back().background = false;
        }
        const auto& and_or = background ? *background : item.and_or;
        for (size_t i = 0; i < and_or.pipelines.size(); ++i) {
            if (control_flow.pending()) {
                return control_flow.status();
            }
            if (i > 0) {
                if (and_or.operators[i - 1] == "&&" && last_code != 0) {
                    continue;
                }
                if (and_or.operators[i - 1] == "||" && last_code == 0) {
                    continue;
                }
            }
            const auto& pipeline = and_or.pipelines[i];
            // Only POSIX adds runtime checks. An earlier command can change the dialect.
            if (config::is_posix_mode() && !skip_validation_mode) {
                if (const auto issue =
                        posix_pipeline_issue(pipeline, source, true, source_command)) {
                    print_error({ErrorType::SYNTAX_ERROR,
                                 "",
                                 "[" + issue->code + "] " + issue->message,
                                 {}});
                    return stop_input(block_depth() == 1 ? cjsh_env::script_error_exit(2)
                                                         : cjsh_env::posix_error_exit(2));
                }
            }
            const std::string_view terminator =
                pipeline.auto_background == syntax::AutoBackground::Notify   ? "&^"
                : pipeline.auto_background == syntax::AutoBackground::Silent ? "&^!"
                                                                             : item_terminator;
            const bool pipeline_tail = list_tail && is_last_item &&
                                       (i + 1 == and_or.pipelines.size()) && !pipeline.negated &&
                                       !pipeline.timed && terminator.empty() &&
                                       pipeline.commands.size() == 1;
            // A failure in a pipeline before && or || is a tested result, not an errexit.
            Shell::ErrexitScope scope(shell.get(), i + 1 < and_or.pipelines.size());
            input_stop_depth = 0;
            if (shell->get_shell_option(ShellOption::Noexec)) {
                last_code = 0;
                continue;
            }
            const size_t pipeline_line = line_at(pipeline.span.begin);
            ActiveLineScope pipeline_line_scope(pipeline_line + 1, source, pipeline.span.begin);
            if ((i == 0 || !config::is_zsh_mode()) &&
                !announce_pipeline(pipeline, source, terminator, pipeline_line)) {
                continue;
            }
            zsh_err_handled_ = false;
            // A command with only assignments runs from its word parts.
            if (pipeline.commands.size() == 1 && terminator.empty() && !pipeline.negated &&
                pipeline.span.begin == pipeline.commands.front().span.begin &&
                pipeline.commands.front().kind == syntax::CommandKind::Simple &&
                pipeline.commands.front().words.empty() &&
                pipeline.commands.front().redirections.empty() &&
                !pipeline.commands.front().assignments.empty()) {
                if (const auto status = try_tree_assignments(pipeline.commands.front(), source)) {
                    cjsh_env::set_underscore_variable("");
                    last_code = *status;
                    if (config::is_bash_mode()) {
                        shell->executor->set_last_single_pipeline_status(last_code);
                        (void)set_last_status(last_code);
                    }
                    if (last_code != 0 && !control_flow.pending() &&
                        failure_stops_shell(last_code)) {
                        input_stop_depth = block_depth() + 1;
                        return cjsh_env::errexit_exit(last_code);
                    }
                    if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                        shell_script_interpreter::detail::is_terminating_signal_exit_code(
                            last_code) ||
                        parameter_expansion_failed()) {
                        return last_code;
                    }
                    continue;
                }
            }
            // A compound command alone runs here. Its own commands apply errexit.
            if (pipeline.commands.size() == 1 && terminator.empty() && !pipeline.negated &&
                pipeline.span.begin == pipeline.commands.front().span.begin &&
                body_checks_status(pipeline.commands.front().kind) &&
                pipeline.commands.front().redirections.empty()) {
                const syntax::Command& command = pipeline.commands.front();
                subshell_tail_exec_allowed_ = pipeline_tail;
                compound_header_failed_ = false;
                last_code =
                    set_last_status(execute_compound(command, source, line_at(command.span.begin)));
                const bool header_failed = std::exchange(compound_header_failed_, false);
                subshell_tail_exec_allowed_ = false;
                if (header_failed && last_code != 0 && !control_flow.pending() &&
                    failure_stops_shell(last_code)) {
                    input_stop_depth = block_depth() + 1;
                    return cjsh_env::errexit_exit(last_code);
                }
                if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                    input_stop_depth == block_depth() + 1 ||
                    shell_script_interpreter::detail::is_terminating_signal_exit_code(last_code) ||
                    parameter_expansion_failed()) {
                    return last_code;
                }
                continue;
            }

            // Standalone (( ... )) and [[ ... ]] without redirections skip pipeline setup.
            if (pipeline.commands.size() == 1 && terminator.empty() && !pipeline.negated &&
                !pipeline.timed && pipeline.span.begin == pipeline.commands.front().span.begin &&
                pipeline.commands.front().redirections.empty() &&
                (pipeline.commands.front().kind == syntax::CommandKind::Arithmetic ||
                 pipeline.commands.front().kind == syntax::CommandKind::Test)) {
                const syntax::Command& command = pipeline.commands.front();
                last_code = with_tree_command(pipeline_line, [&] {
                    if (auto signal =
                            shell_script_interpreter::detail::collect_pending_signal_exit_code()) {
                        return set_last_status(*signal);
                    }
                    if (SignalHandler::startup_interrupted() && !SignalHandler::executing_trap()) {
                        return set_last_status(128 + SIGINT);
                    }
                    int status = execute_compound(command, source, pipeline_line);
                    if (shell && shell->executor) {
                        shell->executor->set_last_single_pipeline_status(status);
                    }
                    (void)set_last_status(status);
                    if (parameter_expansion_failed() || control_flow.pending() ||
                        shell_script_interpreter::detail::is_terminating_signal_exit_code(status)) {
                        return status;
                    }
                    if (auto signal =
                            shell_script_interpreter::detail::collect_pending_signal_exit_code()) {
                        return set_last_status(*signal);
                    }
                    if (failure_stops_shell(status)) {
                        return stop_input(cjsh_env::errexit_exit(status));
                    }
                    return status;
                });
                if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                    input_stop_depth == block_depth() + 1 || parameter_expansion_failed() ||
                    shell_script_interpreter::detail::is_terminating_signal_exit_code(last_code)) {
                    return last_code;
                }
                continue;
            }
            if (pipeline.commands.size() == 1 && terminator.empty() && !pipeline.negated &&
                !pipeline.timed && pipeline.span.begin == pipeline.commands.front().span.begin &&
                pipeline.commands.front().kind == syntax::CommandKind::Simple &&
                pipeline.commands.front().assignments.empty() &&
                pipeline.commands.front().redirections.empty() &&
                !pipeline.commands.front().words.empty() &&
                !shell->get_shell_option(ShellOption::Xtrace) && shell->get_aliases().empty() &&
                shell->get_builtins() != nullptr) {
                const syntax::Command& stage = pipeline.commands.front();
                const syntax::Word& head = stage.words.front();
                if (head.parts.size() == 1 &&
                    head.parts.front().kind == syntax::WordPartKind::Literal &&
                    head.parts.front().generated_text().empty()) {
                    const std::string_view cmd_name =
                        source.substr(head.span.begin, head.span.end - head.span.begin);
                    if (is_fast_standalone_builtin(cmd_name) &&
                        !shell->get_builtins()->is_builtin_disabled(std::string(cmd_name)) &&
                        (functions.empty() || !has_function(std::string(cmd_name))) &&
                        std::none_of(stage.words.begin(), stage.words.end(),
                                     word_has_process_substitution)) {
                        last_code = with_tree_command(pipeline_line, [&] {
                            if (auto signal = shell_script_interpreter::detail::
                                    collect_pending_signal_exit_code()) {
                                return set_last_status(*signal);
                            }
                            if (SignalHandler::startup_interrupted() &&
                                !SignalHandler::executing_trap()) {
                                return set_last_status(128 + SIGINT);
                            }
                            int status = 0;
                            bool handled = false;
                            if (stage.words.size() == 1 &&
                                (cmd_name == ":" || cmd_name == "true" || cmd_name == "false")) {
                                shell->mark_terminal_dirty();
                                cjsh_env::set_underscore_variable(cmd_name);
                                status = cmd_name == "false" ? 1 : 0;
                                handled = true;
                            } else if (stage.words.size() == 1 &&
                                       (cmd_name == "break" || cmd_name == "continue") &&
                                       enclosing_loop_count() > 0) {
                                shell->mark_terminal_dirty();
                                control_flow.request_loop(cmd_name == "break"
                                                              ? ControlFlowKind::Break
                                                              : ControlFlowKind::Continue,
                                                          1);
                                cjsh_env::set_underscore_variable(cmd_name);
                                status = 0;
                                handled = true;
                            } else if (cmd_name == "return" && stage.words.size() <= 2 &&
                                       (in_function_call() || in_source_scope()) &&
                                       !(config::is_zsh_mode() &&
                                         trap_manager_has_active_err_trap())) {
                                if (stage.words.size() == 1) {
                                    shell->mark_terminal_dirty();
                                    // A trap action returns the status from before the action.
                                    status = trap_manager_active_return_status(
                                                 function_scope_depth(), source_scope_depth())
                                                 .value_or(pipeline_status_utils::last_status());
                                    control_flow.request_return(status);
                                    cjsh_env::set_underscore_variable("return");
                                    handled = true;
                                } else {
                                    const syntax::Word& code_word = stage.words[1];
                                    if (code_word.parts.size() == 1 &&
                                        code_word.parts[0].kind == syntax::WordPartKind::Literal &&
                                        code_word.parts[0].generated_text().empty()) {
                                        const std::string_view code_text = source.substr(
                                            code_word.span.begin,
                                            code_word.span.end - code_word.span.begin);
                                        long long parsed_code = 0;
                                        if (parse_fast_signed_decimal(code_text, parsed_code) &&
                                            parsed_code >= 0 && parsed_code <= 255) {
                                            shell->mark_terminal_dirty();
                                            status = static_cast<int>(parsed_code);
                                            control_flow.request_return(status);
                                            cjsh_env::set_underscore_variable(code_text);
                                            handled = true;
                                        }
                                    }
                                }
                            } else if (cmd_name == "[" || cmd_name == "test") {
                                const bool is_bracket = cmd_name == "[";
                                const size_t expected_binary = is_bracket ? 5 : 4;
                                const size_t expected_unary = is_bracket ? 4 : 3;
                                const bool closing_ok =
                                    !is_bracket ||
                                    (stage.words.back().parts.size() == 1 &&
                                     stage.words.back().parts[0].kind ==
                                         syntax::WordPartKind::Literal &&
                                     stage.words.back().parts[0].generated_text().empty() &&
                                     source.substr(stage.words.back().span.begin,
                                                   stage.words.back().span.end -
                                                       stage.words.back().span.begin) == "]");
                                if (closing_ok && (stage.words.size() == expected_binary ||
                                                   stage.words.size() == expected_unary)) {
                                    const bool is_binary = stage.words.size() == expected_binary;
                                    const syntax::Word& op_word = stage.words[is_binary ? 2 : 1];
                                    if (op_word.parts.size() == 1 &&
                                        op_word.parts[0].kind == syntax::WordPartKind::Literal &&
                                        op_word.parts[0].generated_text().empty()) {
                                        const std::string_view op =
                                            source.substr(op_word.span.begin,
                                                          op_word.span.end - op_word.span.begin);
                                        enum class FastTestOp : std::uint8_t {
                                            None,
                                            Eq,
                                            Ne,
                                            Lt,
                                            Le,
                                            Gt,
                                            Ge,
                                            StrEq,
                                            StrNe,
                                            NonEmpty,
                                            Empty
                                        };
                                        FastTestOp fast_op = FastTestOp::None;
                                        if (is_binary) {
                                            if (op.size() == 3 && op[0] == '-') {
                                                if (op == "-eq") {
                                                    fast_op = FastTestOp::Eq;
                                                } else if (op == "-ne") {
                                                    fast_op = FastTestOp::Ne;
                                                } else if (op == "-lt") {
                                                    fast_op = FastTestOp::Lt;
                                                } else if (op == "-le") {
                                                    fast_op = FastTestOp::Le;
                                                } else if (op == "-gt") {
                                                    fast_op = FastTestOp::Gt;
                                                } else if (op == "-ge") {
                                                    fast_op = FastTestOp::Ge;
                                                }
                                            } else if (op == "=" ||
                                                       (op == "==" && !config::is_posix_mode())) {
                                                fast_op = FastTestOp::StrEq;
                                            } else if (op == "!=") {
                                                fast_op = FastTestOp::StrNe;
                                            }
                                        } else if (op == "-n") {
                                            fast_op = FastTestOp::NonEmpty;
                                        } else if (op == "-z") {
                                            fast_op = FastTestOp::Empty;
                                        }
                                        if (fast_op != FastTestOp::None) {
                                            const bool is_numeric_op = fast_op >= FastTestOp::Eq &&
                                                                       fast_op <= FastTestOp::Ge;
                                            std::string ifs_storage;
                                            const std::string_view ifs =
                                                cjsh_env::get_ifs_delimiters_view(ifs_storage);
                                            const bool default_ifs = (ifs == " \t\n");
                                            const bool noglob =
                                                shell->get_shell_option(ShellOption::Noglob);
                                            const bool nounset =
                                                shell->get_shell_option(ShellOption::Nounset);

                                            struct FastOperand {
                                                const syntax::WordPart* arith = nullptr;
                                                std::string_view text;
                                                long long num = 0;

                                                bool set_text(std::string_view value,
                                                              bool numeric) {
                                                    text = value;
                                                    return !numeric ||
                                                           parse_fast_signed_decimal(value, num);
                                                }
                                            };
                                            const auto prepare_operand =
                                                [&](const syntax::Word& w,
                                                    FastOperand& out) -> bool {
                                                if (w.parts.size() != 1) {
                                                    return false;
                                                }
                                                const syntax::WordPart& part = w.parts[0];
                                                if (&part == skipped_part_ ||
                                                    !part.generated_text().empty()) {
                                                    return false;
                                                }
                                                if (part.kind == syntax::WordPartKind::Literal) {
                                                    const std::string_view raw = source.substr(
                                                        part.span.begin,
                                                        part.span.end - part.span.begin);
                                                    if (!is_numeric_op &&
                                                        ((!raw.empty() && raw[0] == '~') ||
                                                         syntax::may_have_zsh_pattern(raw) ||
                                                         raw.find_first_of("{}*?[]") !=
                                                             std::string_view::npos)) {
                                                        return false;
                                                    }
                                                    return out.set_text(raw, is_numeric_op);
                                                }
                                                if (part.kind == syntax::WordPartKind::Arithmetic) {
                                                    if (!default_ifs || !is_numeric_op) {
                                                        return false;
                                                    }
                                                    out.arith = &part;
                                                    return true;
                                                }
                                                if (part.kind == syntax::WordPartKind::Parameter) {
                                                    if (!default_ifs) {
                                                        return false;
                                                    }
                                                    std::string_view name_view;
                                                    if (!extract_plain_param_name(part, source,
                                                                                  name_view)) {
                                                        return false;
                                                    }
                                                    const auto lookup =
                                                        variable_manager.find_plain_scalar_ptr(
                                                            std::string(name_view));
                                                    if (!lookup.resolved ||
                                                        lookup.value == nullptr ||
                                                        lookup.value->empty()) {
                                                        return false;
                                                    }
                                                    const std::string_view val = *lookup.value;
                                                    if (!is_numeric_op) {
                                                        for (const char ch : val) {
                                                            if (ch == ' ' || ch == '\t' ||
                                                                ch == '\n' ||
                                                                (!noglob &&
                                                                 (ch == '*' || ch == '?' ||
                                                                  ch == '['))) {
                                                                return false;
                                                            }
                                                        }
                                                    }
                                                    return out.set_text(val, is_numeric_op);
                                                }
                                                if (part.kind ==
                                                    syntax::WordPartKind::DoubleQuoted) {
                                                    const auto& inner_parts = part.parts();
                                                    if (inner_parts.empty()) {
                                                        const std::string_view inner =
                                                            source.substr(part.span.begin + 1,
                                                                          part.span.end -
                                                                              part.span.begin - 2);
                                                        if (!is_numeric_op &&
                                                            inner.find('\\') !=
                                                                std::string_view::npos) {
                                                            return false;
                                                        }
                                                        return out.set_text(inner, is_numeric_op);
                                                    }
                                                    if (inner_parts.size() == 1 &&
                                                        inner_parts[0].span.begin ==
                                                            part.span.begin + 1 &&
                                                        inner_parts[0].span.end ==
                                                            part.span.end - 1) {
                                                        std::string_view name_view;
                                                        if (!extract_plain_param_name(
                                                                inner_parts[0], source,
                                                                name_view)) {
                                                            return false;
                                                        }
                                                        const auto lookup =
                                                            variable_manager.find_plain_scalar_ptr(
                                                                std::string(name_view));
                                                        if (!lookup.resolved) {
                                                            return false;
                                                        }
                                                        if (lookup.value == nullptr) {
                                                            if (nounset) {
                                                                return false;
                                                            }
                                                            if (is_numeric_op) {
                                                                return false;
                                                            }
                                                            out.text = {};
                                                            return true;
                                                        }
                                                        return out.set_text(*lookup.value,
                                                                            is_numeric_op);
                                                    }
                                                }
                                                return false;
                                            };

                                            FastOperand lhs;
                                            FastOperand rhs;
                                            bool ready = prepare_operand(
                                                stage.words[is_binary ? 1 : 2], lhs);
                                            if (ready && is_binary) {
                                                // The left operand can change the right one.
                                                const auto& right = stage.words[3];
                                                ready = (!lhs.arith ||
                                                         (right.parts.size() == 1 &&
                                                          right.parts.front().kind ==
                                                              syntax::WordPartKind::Literal)) &&
                                                        prepare_operand(right, rhs);
                                            }
                                            if (ready) {
                                                bool eval_ok = true;
                                                if (lhs.arith != nullptr) {
                                                    eval_ok = evaluate_arithmetic_part(
                                                                  *lhs.arith, source, lhs.num) &&
                                                              !parameter_expansion_failed();
                                                }
                                                if (eval_ok && is_binary && rhs.arith != nullptr) {
                                                    eval_ok = evaluate_arithmetic_part(
                                                                  *rhs.arith, source, rhs.num) &&
                                                              !parameter_expansion_failed();
                                                }
                                                if (!eval_ok) {
                                                    status = 1;
                                                } else {
                                                    bool result = false;
                                                    switch (fast_op) {
                                                        case FastTestOp::Eq:
                                                            result = lhs.num == rhs.num;
                                                            break;
                                                        case FastTestOp::Ne:
                                                            result = lhs.num != rhs.num;
                                                            break;
                                                        case FastTestOp::Lt:
                                                            result = lhs.num < rhs.num;
                                                            break;
                                                        case FastTestOp::Le:
                                                            result = lhs.num <= rhs.num;
                                                            break;
                                                        case FastTestOp::Gt:
                                                            result = lhs.num > rhs.num;
                                                            break;
                                                        case FastTestOp::Ge:
                                                            result = lhs.num >= rhs.num;
                                                            break;
                                                        case FastTestOp::StrEq:
                                                            result = lhs.text == rhs.text;
                                                            break;
                                                        case FastTestOp::StrNe:
                                                            result = lhs.text != rhs.text;
                                                            break;
                                                        case FastTestOp::NonEmpty:
                                                            result = !lhs.text.empty();
                                                            break;
                                                        case FastTestOp::Empty:
                                                            result = lhs.text.empty();
                                                            break;
                                                        case FastTestOp::None:
                                                            break;
                                                    }
                                                    shell->mark_terminal_dirty();
                                                    status = result ? 0 : 1;
                                                    if (is_bracket) {
                                                        cjsh_env::set_underscore_variable("]");
                                                    } else {
                                                        const FastOperand& last =
                                                            is_binary ? rhs : lhs;
                                                        if (last.arith != nullptr) {
                                                            char num_buf[32];
                                                            const auto [ptr, ec] = std::to_chars(
                                                                num_buf, num_buf + sizeof(num_buf),
                                                                last.num);
                                                            if (ec == std::errc{}) {
                                                                cjsh_env::set_underscore_variable(
                                                                    std::string_view(
                                                                        num_buf,
                                                                        static_cast<size_t>(
                                                                            ptr - num_buf)));
                                                            }
                                                        } else {
                                                            cjsh_env::set_underscore_variable(
                                                                last.text);
                                                        }
                                                    }
                                                }
                                                handled = true;
                                            }
                                        }
                                    }
                                }
                            }
                            if (!handled) {
                                std::vector<std::string> args;
                                args.reserve(stage.words.size());
                                try {
                                    args.emplace_back(cmd_name);
                                    for (size_t w = 1; w < stage.words.size(); ++w) {
                                        expand_command_word(stage.words[w], source, args);
                                    }
                                    shell->mark_terminal_dirty();
                                    const auto builtin_status =
                                        shell->get_builtins()->try_builtin_or_runtime_command(args);
                                    status = builtin_status.value_or(1);
                                    cjsh_env::set_underscore_variable(args.back());
                                } catch (const std::runtime_error& error) {
                                    status = handle_runtime_exception(error);
                                }
                            }
                            if (shell && shell->executor) {
                                shell->executor->set_last_single_pipeline_status(status);
                            }
                            (void)set_last_status(status);
                            if (parameter_expansion_failed() || control_flow.pending() ||
                                shell_script_interpreter::detail::is_terminating_signal_exit_code(
                                    status)) {
                                return status;
                            }
                            if (auto signal = shell_script_interpreter::detail::
                                    collect_pending_signal_exit_code()) {
                                return set_last_status(*signal);
                            }
                            if (failure_stops_shell(status)) {
                                return stop_input(cjsh_env::errexit_exit(status));
                            }
                            return status;
                        });
                        if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                            input_stop_depth == block_depth() + 1 || parameter_expansion_failed() ||
                            shell_script_interpreter::detail::is_terminating_signal_exit_code(
                                last_code)) {
                            return last_code;
                        }
                        continue;
                    }
                }
            }
            if (pipeline.commands.empty()) {
                if (pipeline.timed) {
                    const PipelineTimer timer(pipeline.time_posix);
                }
                last_code = set_last_status(pipeline.negated ? 1 : 0);
                continue;
            }
            if (auto status = try_alias_pipeline(pipeline, source, terminator, pipeline_line)) {
                last_code = *status;
                if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                    input_stop_depth == block_depth() + 1 || parameter_expansion_failed() ||
                    shell_script_interpreter::detail::is_terminating_signal_exit_code(last_code)) {
                    return last_code;
                }
                continue;
            }
            last_code = with_tree_command(pipeline_line, [&] {
                if (auto signal =
                        shell_script_interpreter::detail::collect_pending_signal_exit_code()) {
                    return set_last_status(*signal);
                }
                if (SignalHandler::startup_interrupted() && !SignalHandler::executing_trap()) {
                    return set_last_status(128 + SIGINT);
                }
                Shell::ErrexitScope negation(shell.get(), pipeline.negated);
                int status;
                try {
                    tree_status_exempt = false;
                    subshell_tail_exec_allowed_ = pipeline_tail;
                    status = execute_expanded_pipeline(pipeline, source, terminator, pipeline_line);
                    subshell_tail_exec_allowed_ = false;
                } catch (const std::runtime_error& error) {
                    subshell_tail_exec_allowed_ = false;
                    status = handle_runtime_exception(error);
                }
                (void)set_last_status(status);
                if (parameter_expansion_failed() || control_flow.pending() ||
                    shell_script_interpreter::detail::is_terminating_signal_exit_code(status)) {
                    return status;
                }
                if (auto signal =
                        shell_script_interpreter::detail::collect_pending_signal_exit_code()) {
                    return set_last_status(*signal);
                }
                if (std::exchange(tree_status_exempt, false)) {
                    return status;
                }
                if (failure_stops_shell(status)) {
                    return stop_input(cjsh_env::errexit_exit(status));
                }
                return status;
            });
            if (control_flow.pending() || cjsh_env::exit_requested() || list_abort_ ||
                input_stop_depth == block_depth() + 1 || parameter_expansion_failed() ||
                shell_script_interpreter::detail::is_terminating_signal_exit_code(last_code)) {
                return last_code;
            }
        }
    }
    // The legacy line loop stops a script after a command that is not found, also
    // when it ran before && or ||.
    if (last_code == exit_command_not_found && shell->should_abort_on_nonzero_exit(last_code)) {
        input_stop_depth = block_depth() + 1;
        return cjsh_env::errexit_exit(last_code);
    }
    return last_code;
}

std::optional<int> ShellScriptInterpreter::try_alias_pipeline(const syntax::Pipeline& pipeline,
                                                              std::string_view source,
                                                              std::string_view terminator,
                                                              size_t line) {
    // Only the native dialect expands aliases when each pipeline runs.
    if (config::shell_dialect() != config::ShellDialect::Cjsh ||
        source.data() == expanded_alias_source || shell->get_aliases().empty() ||
        !shell->get_shell_option(ShellOption::ExpandAliases)) {
        return std::nullopt;
    }
    // A compound body expands its aliases when its own commands run.
    if (std::none_of(pipeline.commands.begin(), pipeline.commands.end(),
                     [&](const syntax::Command& stage) { return command_alias(stage, source); })) {
        return std::nullopt;
    }
    std::string text(source.substr(pipeline.span.begin, pipeline.span.end - pipeline.span.begin));
    if (!terminator.empty()) {
        text += ' ';
        text += terminator;
    }
    // A pending document can follow other pipelines on the same source line.
    bool pending_document = false;
    for (const auto& stage : pipeline.commands) {
        for (const auto& redirect : stage.redirections) {
            const auto& document = redirect.here_document;
            if (!document || document->body.begin < pipeline.span.end) {
                continue;
            }
            if (!pending_document) {
                text += '\n';
                pending_document = true;
            }
            const auto body = document->body;
            text.append(source.substr(body.begin, body.end - body.begin));
            if (body.end < source.size()) {
                text += document->delimiter;
                text += '\n';
            }
        }
    }
    const std::string expanded = parser->expand_aliases(text);
    if (expanded == text) {
        return std::nullopt;
    }
    return with_tree_command(line, [&] {
        int status;
        try {
            const auto replacement = syntax::parse_program(
                expanded, syntax::with_runtime_extensions(syntax::current_grammar_rules()));
            const auto previous = std::exchange(expanded_alias_source, expanded.data());
            status = execute_tree_list(replacement, expanded, 0, line);
            expanded_alias_source = previous;
        } catch (const syntax::SyntaxError&) {
            status = execute_source(expanded, line, true, true);
        }
        return input_stop_depth == block_depth() + 1 ? stop_input(status) : status;
    });
}

int ShellScriptInterpreter::execute_expanded_pipeline(const syntax::Pipeline& pipeline,
                                                      std::string_view source,
                                                      std::string_view terminator,
                                                      size_t pipeline_line) {
    const bool tail_exec = std::exchange(subshell_tail_exec_allowed_, false);
    if (pipeline.commands.empty()) {
        return 0;
    }
    std::optional<PipelineTimer> timer;
    if (pipeline.timed) {
        timer.emplace(pipeline.time_posix);
    }
    const size_t stage_count = pipeline.commands.size();
    // The descriptors that a stage keeps open for its command. See pin_command_redirections.
    struct KeptDescriptors {
        std::vector<int> fds;
        ~KeptDescriptors() {
            for (const int fd : fds) {
                cjsh_filesystem::safe_close(fd);
            }
        }
    } kept_descriptors;
    Command single_stage;
    std::vector<Command> pipeline_stages(stage_count > 1 ? stage_count : 0);
    Command* const stages = stage_count == 1 ? &single_stage : pipeline_stages.data();
    const auto prepare_stage = [&](Command& prepared, size_t i, size_t stage_line) -> int {
        const auto& stage = pipeline.commands[i];
        ActiveLineScope line_scope(stage_line + 1, source, stage.span.begin);
        if (tracks_bash_command_ && stage_count > 1 && stage.kind == syntax::CommandKind::Simple &&
            !trap_manager_action_running()) {
            variable_manager.set_bash_command(syntax::print_command(stage, source));
        }
        pending_assignment_exit_status.reset();
        try {
            prepared.zsh_simple_command =
                config::is_zsh_mode() && stage.kind == syntax::CommandKind::Simple;
            std::optional<TreeNode> deferred_node;
            bool redirections_first = false;
            if (stage.kind == syntax::CommandKind::Subshell) {
                prepared.original_text =
                    source.substr(stage.span.begin, stage.span.end - stage.span.begin);
                // A subshell with redirections also runs in a child of the executor. That child
                // does the redirections, as in Bash and Zsh. A copy of a replaced
                // descriptor in this process would stay open in each background command of
                // the subshell.
                prepared.subshell_job =
                    shell->is_job_control_enabled() || !stage.redirections.empty();
                prepared.subshell_stage = true;
                prepared.tree_action = [this, &stage, source, stage_line,
                                        job = prepared.subshell_job] {
                    return execute_subshell_body(
                        [&] {
                            return execute_tree_list(stage.lists.front(), source, stage.span.begin,
                                                     stage_line);
                        },
                        job, source.substr(stage.span.begin, stage.span.end - stage.span.begin));
                };
            } else if (stage.kind != syntax::CommandKind::Simple || stage.words.empty()) {
                TreeNode node{&stage, source, stage_line, stage_count, 0};
                if (stage_count > 1 || !terminator.empty() || !stage.redirections.empty()) {
                    prepared.original_text =
                        source.substr(stage.span.begin, stage.span.end - stage.span.begin);
                }
                deferred_node = node;
            } else if (config::is_zsh_mode() && !stage.assignments.empty() &&
                       declaration_utility(source.substr(
                           stage.words.front().span.begin,
                           stage.words.front().span.end - stage.words.front().span.begin))) {
                // Zsh expands declaration operands inside the temporary assignment scope.
                prepared.original_text =
                    source.substr(stage.span.begin, stage.span.end - stage.span.begin);
                prepared.tree_action = [this, &stage, source] {
                    VariableManager::ZshCommandScope bindings(variable_manager);
                    const auto result = try_tree_assignments(stage, source, true, 0, &bindings);
                    if (!result || *result != 0) {
                        return result.value_or(1);
                    }
                    Command declaration;
                    expand_arguments(stage, source, declaration, ArgumentPhase::Words,
                                     bindings.trace);
                    if (declaration.tree_action) {
                        return declaration.tree_action();
                    }
                    return dispatch_arguments(std::move(declaration));
                };
            } else {
                // XCU 2.9.1 does the redirections of a command before it expands the prefix
                // assignments. yash and Zsh do the same. Only an expansion and the
                // error of a readonly name can show the order.
                redirections_first =
                    config::is_posix_mode() && !stage.redirections.empty() &&
                    std::any_of(stage.assignments.begin(), stage.assignments.end(),
                                [source](const syntax::Word& word) {
                                    if (std::any_of(word.parts.begin(), word.parts.end(),
                                                    word_part_has_expansion)) {
                                        return true;
                                    }
                                    const auto text = source.substr(
                                        word.span.begin, word.span.end - word.span.begin);
                                    return readonly_manager_is_declared(
                                        std::string(text.substr(0, text.find('='))));
                                });
                expand_arguments(stage, source, prepared,
                                 redirections_first ? ArgumentPhase::Words : ArgumentPhase::All);
            }
            struct SavedNamedFdBinding {
                std::string name;
                bool had_value = false;
                std::string old_value;
            };
            auto saved_named_fds = std::make_shared<std::vector<SavedNamedFdBinding>>();
            std::vector<int> allocated_named_fds;
            auto restore_named_fds = [this, saved_named_fds] {
                for (auto it = saved_named_fds->rbegin(); it != saved_named_fds->rend(); ++it) {
                    if (it->had_value) {
                        (void)variable_manager.assign_variable(it->name, it->old_value, false);
                    } else {
                        (void)variable_manager.unset_variable(it->name);
                    }
                }
            };
            auto allocate_named_fd = [&]() -> int {
                int candidate = 10;
                while (candidate < 1024) {
                    const bool used_here =
                        std::find(allocated_named_fds.begin(), allocated_named_fds.end(),
                                  candidate) != allocated_named_fds.end() ||
                        prepared.redirects_fd(candidate);
                    if (!used_here && fcntl(candidate, F_GETFD) == -1 && errno == EBADF) {
                        allocated_named_fds.push_back(candidate);
                        return candidate;
                    }
                    ++candidate;
                }
                throw InterpreterError("unable to allocate file descriptor");
            };
            for (const auto& redirect : stage.redirections) {
                auto type = tree_redirection_type(redirect);
                std::string value;
                const size_t redirection_index = prepared.redirection_order.size();
                if (redirect.here_document) {
                    value = here_document_body(source, *redirect.here_document);
                } else if (process_substitution(redirect.target)) {
                    value = source.substr(redirect.target.span.begin,
                                          redirect.target.span.end - redirect.target.span.begin);
                    auto substitution =
                        prepare_process_substitution(redirect.target.parts.front(), source);
                    substitution.destination = ProcessSubstitutionDestination::Redirection;
                    substitution.index = redirection_index;
                    prepared.process_substitutions.push_back(std::move(substitution));
                } else {
                    value = expand_redirection_target(redirect.target, source, redirect.op);
                }
                if (redirect.here_document && !redirect.here_document->quoted) {
                    expand_here_document(value, source);
                    if (parameter_expansion_failed()) {
                        restore_named_fds();
                        return 1;
                    }
                }
                int fd = redirect.fd;
                int target = -1;
                if (!redirect.fd_variable.empty()) {
                    if (type == CommandRedirectionType::Duplicate && value == "-") {
                        const auto existing =
                            variable_manager.get_variable_if_set(redirect.fd_variable);
                        int close_fd = -1;
                        if (!existing || existing->empty() ||
                            !numeric_utils::parse_int_strict(*existing, close_fd) || close_fd < 0) {
                            throw InterpreterError("invalid file descriptor: " +
                                                   redirect.fd_variable);
                        }
                        prepared.add_redirection(CommandRedirectionType::Close, "", close_fd, -1);
                        continue;
                    }
                    const auto name =
                        redirect.fd_variable.substr(0, redirect.fd_variable.find('['));
                    if (!variable_manager.writable(name, "redirection")) {
                        throw InterpreterError(
                            redirect.fd_variable + ": cannot assign file descriptor",
                            InterpreterError::Kind::Command);
                    }
                    const int allocated_fd = allocate_named_fd();
                    const auto prior = variable_manager.get_variable_if_set(redirect.fd_variable);
                    saved_named_fds->push_back(
                        {redirect.fd_variable, prior.has_value(), prior.value_or("")});
                    if (!variable_manager.assign_variable(redirect.fd_variable,
                                                          std::to_string(allocated_fd), false)) {
                        throw InterpreterError(
                            redirect.fd_variable + ": cannot assign file descriptor",
                            InterpreterError::Kind::Command);
                    }
                    fd = allocated_fd;
                    if (type == CommandRedirectionType::Input) {
                        type = CommandRedirectionType::FdInput;
                    } else if (type == CommandRedirectionType::Output ||
                               type == CommandRedirectionType::StderrOutput) {
                        type = CommandRedirectionType::FdOutput;
                    }
                }
                if (type == CommandRedirectionType::Duplicate) {
                    if (fd < 0) {
                        fd = redirect.op == ">&" ? STDOUT_FILENO : STDIN_FILENO;
                    }
                    const bool move = value.size() > 1 && value.back() == '-';
                    const auto number =
                        std::string_view(value).substr(0, value.size() - (move ? 1 : 0));
                    const bool digits = !number.empty() && number.find_first_not_of("0123456789") ==
                                                               std::string_view::npos;

                    if (value == "-") {
                        type = CommandRedirectionType::Close;
                    } else if (digits && numeric_utils::parse_int_strict(number, target)) {
                        if (move) {
                            if (target != fd) {
                                prepared.add_redirection(type, "", fd, target);
                            }
                            prepared.add_redirection(CommandRedirectionType::Close, "", target);
                            continue;
                        }
                    } else if (!digits && redirect.op == ">&" && fd == STDOUT_FILENO &&
                               redirect.fd_variable.empty() && !config::is_posix_mode()) {
                        type = CommandRedirectionType::BothOutput;
                    } else if (config::is_posix_mode()) {
                        throw InterpreterError("invalid file descriptor: " + value);
                    } else {
                        throw InterpreterError(value + ": ambiguous redirect",
                                               InterpreterError::Kind::Command);
                    }
                } else if (type == CommandRedirectionType::ReadWrite && fd < 0) {
                    fd = STDIN_FILENO;
                }
                prepared.add_redirection(type, std::move(value), fd, target);
                if (redirect.op.rfind("&>", 0) == 0 && type != CommandRedirectionType::BothOutput) {
                    prepared.add_redirection(CommandRedirectionType::Duplicate, "", STDERR_FILENO,
                                             fd < 0 ? STDOUT_FILENO : fd);
                }
            }
            prepared.named_fds = allocated_named_fds;
            if (!saved_named_fds->empty()) {
                prepared.rollback_named_fds = restore_named_fds;
            }
            if (i < pipeline.operators.size() && pipeline.operators[i] == "|&") {
                prepared.add_redirection(CommandRedirectionType::Duplicate, "", STDERR_FILENO,
                                         STDOUT_FILENO);
            }
            if (redirections_first) {
                bool invoked = false;
                bool readonly_name = false;
                const int status = shell->executor->pin_command_redirections(
                    prepared,
                    [&] {
                        expand_arguments(stage, source, prepared, ArgumentPhase::Assignments);
                        // Report a readonly name while the redirections of the command apply.
                        std::vector<std::pair<std::string, std::string>> assignments;
                        const size_t first_word = prepared.collect_env_assignments(assignments);
                        readonly_name = !cjsh_env::remove_readonly_assignments(
                            assignments, first_word < prepared.args.size());
                        return readonly_name
                                   ? cjsh_env::readonly_assignment_exit(prepared.args, first_word)
                                   : 0;
                    },
                    kept_descriptors.fds, invoked);
                if (!invoked || readonly_name) {
                    // A redirection or an assignment failed. The stage starts no command and
                    // gives the status, so the pipeline applies its negation to it.
                    prepared.redirection_order.clear();
                    prepared.tree_action = [status] { return status; };
                } else if (status != 0) {
                    pending_assignment_exit_status.reset();
                    return status;
                }
            }
            prepared.empty_command_status =
                std::exchange(pending_assignment_exit_status, std::nullopt).value_or(0);
            if (deferred_node) {
                deferred_node->empty_command_status = prepared.empty_command_status;
                prepared.tree_action = [this, node = *deferred_node] {
                    return run_tree_node(node);
                };
                if (stage.kind == syntax::CommandKind::Simple && !allocated_named_fds.empty()) {
                    // Without a command word, the descriptors of {name}>file do not stay open.
                    prepared.tree_action = [action = std::move(prepared.tree_action),
                                            allocated_named_fds, restore_named_fds] {
                        const int status = action();
                        restore_named_fds();
                        for (const int descriptor : allocated_named_fds) {
                            cjsh_filesystem::safe_close(descriptor);
                        }
                        return status;
                    };
                }
            } else if (!prepared.traced && !prepared.tree_action &&
                       prepared.process_substitutions.empty() &&
                       (stage_count != 1 || pipeline.negated || !terminator.empty() ||
                        !prepared.redirection_order.empty())) {
                // The direct dispatch traces its own command. A command with a
                // redirection, a pipeline stage, and a negated or background command
                // write the trace here, before the redirections take effect. A command
                // with a process substitution writes it when the path is known.
                shell->trace_command(prepared.args, prepared.assignment_word_count);
            }
        } catch (const std::runtime_error& error) {
            if (prepared.rollback_named_fds) {
                prepared.rollback_named_fds();
            }
            pending_assignment_exit_status.reset();
            return handle_runtime_exception(error);
        }
        return 0;
    };
    const bool nounset = shell && shell->get_shell_option(ShellOption::Nounset);
    auto plain_param_is_side_effect_free = [&](const syntax::WordPart& part, bool quoted,
                                               bool allow_unset) -> bool {
        std::string_view param_name;
        if (!extract_plain_param_name(part, source, param_name) || param_name == "_" ||
            is_dynamic_parameter(param_name)) {
            return false;
        }
        const std::string name_str(param_name);
        const auto lookup = variable_manager.find_plain_scalar_ptr(name_str);
        if (!lookup.resolved) {
            return false;
        }
        if (lookup.value == nullptr) {
            return allow_unset && !nounset;
        }
        if (!quoted && lookup.value->find_first_of("*?[\\({") != std::string::npos) {
            return false;
        }
        return true;
    };
    auto word_is_side_effect_free_literal = [&](const syntax::Word& word,
                                                bool allow_unset_param) -> bool {
        if (word.parts.empty()) {
            return false;
        }
        for (size_t part_idx = 0; part_idx < word.parts.size(); ++part_idx) {
            const auto& part = word.parts[part_idx];
            switch (part.kind) {
                case syntax::WordPartKind::Literal: {
                    const std::string_view text = std::string_view(source).substr(
                        part.span.begin, part.span.end - part.span.begin);
                    if (part_idx == 0 && !text.empty() && text.front() == '~') {
                        return false;
                    }
                    if (syntax::may_have_zsh_pattern(text) ||
                        text.find_first_of("*?[{}") != std::string_view::npos) {
                        return false;
                    }
                    break;
                }
                case syntax::WordPartKind::Escape:
                case syntax::WordPartKind::SingleQuoted:
                    break;
                case syntax::WordPartKind::Parameter:
                    if (!plain_param_is_side_effect_free(part, false, allow_unset_param)) {
                        return false;
                    }
                    break;
                case syntax::WordPartKind::DoubleQuoted: {
                    for (const auto& sub : part.parts()) {
                        if (sub.kind == syntax::WordPartKind::Literal ||
                            sub.kind == syntax::WordPartKind::Escape) {
                            continue;
                        }
                        if (sub.kind == syntax::WordPartKind::Parameter &&
                            plain_param_is_side_effect_free(sub, true, allow_unset_param)) {
                            continue;
                        }
                        return false;
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    };
    auto redirection_can_prepare_in_parent = [&](const syntax::Redirection& redirect) -> bool {
        if (redirect.here_document || !redirect.fd_variable.empty()) {
            return false;
        }
        if (redirect.op == "<<<") {
            return false;
        }
        if (redirect.op == ">&" || redirect.op == "<&") {
            if (redirect.target.parts.size() != 1 ||
                redirect.target.parts[0].kind != syntax::WordPartKind::Literal ||
                !redirect.target.parts[0].generated_text().empty()) {
                return false;
            }
            const std::string_view target = std::string_view(source).substr(
                redirect.target.span.begin, redirect.target.span.end - redirect.target.span.begin);
            if (target == "-") {
                return true;
            }
            const bool move = target.size() > 1 && target.back() == '-';
            const std::string_view digits = move ? target.substr(0, target.size() - 1) : target;
            int parsed = -1;
            return !digits.empty() &&
                   digits.find_first_not_of("0123456789") == std::string_view::npos &&
                   numeric_utils::parse_int_strict(digits, parsed) && parsed >= 0;
        }
        return word_is_side_effect_free_literal(redirect.target, false);
    };
    auto stage_can_prepare_in_parent = [&](const syntax::Command& stage) -> bool {
        if (stage.kind != syntax::CommandKind::Simple || !stage.assignments.empty() ||
            stage.words.empty()) {
            return false;
        }
        if (shell && shell->get_shell_option(ShellOption::Xtrace)) {
            return false;
        }
        for (size_t word_idx = 0; word_idx < stage.words.size(); ++word_idx) {
            if (!word_is_side_effect_free_literal(stage.words[word_idx], word_idx > 0)) {
                return false;
            }
        }
        return std::all_of(stage.redirections.begin(), stage.redirections.end(),
                           redirection_can_prepare_in_parent);
    };
    size_t stage_counted = pipeline.span.begin;
    size_t stage_line = pipeline_line;
    for (size_t i = 0; i < stage_count; ++i) {
        const auto& stage = pipeline.commands[i];
        stage_line += static_cast<size_t>(
            std::count(source.begin() + static_cast<std::ptrdiff_t>(stage_counted),
                       source.begin() + static_cast<std::ptrdiff_t>(stage.span.begin), '\n'));
        stage_counted = stage.span.begin;
        Command& stage_cmd = stage_count == 1 ? single_stage : pipeline_stages[i];
        stage_cmd.source_line = stage_line + 1;
        // POSIX: jobs prints the command that the user gave, as Bash, yash, and zsh do. Bash
        // also prints the text of each here-document. yash prints one line.
        if (stage.kind == syntax::CommandKind::Simple &&
            (terminator == "&" || shell->is_job_control_enabled())) {
            stage_cmd.job_text = config::is_bash_mode() ? syntax::print_command(stage, source)
                                                        : syntax::print_command_line(stage, source);
        }
        // Expansions of a background command must not change the parent shell.
        if ((stage_count > 1 || terminator == "&") && !stage_can_prepare_in_parent(stage)) {
            stage_cmd.original_text =
                source.substr(stage.span.begin, stage.span.end - stage.span.begin);
            stage_cmd.prepare_in_child = [&, i, stage_line](Command& prepared) {
                return prepare_stage(prepared, i, stage_line);
            };
        } else {
            const int status = prepare_stage(stage_cmd, i, stage_line);
            if (status != 0) {
                return status;
            }
        }
    }
    std::optional<std::string> last_argument;
    if (stage_count == 1 && terminator.empty() &&
        pipeline.commands.front().kind == syntax::CommandKind::Simple) {
        const size_t first = single_stage.assignment_word_count;
        if (single_stage.args.size() > first) {
            last_argument = single_stage.args.back();

        } else {
            last_argument.emplace();
        }
    }

    if (tail_exec && stage_count == 1 && !pipeline.negated && !pipeline.timed &&
        terminator.empty() && !single_stage.tree_action &&
        single_stage.process_substitutions.empty() &&
        !trap_manager_has_active_traps_for_current_pid()) {
        single_stage.tail_exec = true;
    }
    const bool direct = stage_count == 1 && !pipeline.negated && terminator.empty() &&
                        !single_stage.tree_action && single_stage.redirection_order.empty() &&
                        single_stage.process_substitutions.empty();
    stages[0].negate_pipeline = pipeline.negated;
    auto& last_stage = stages[stage_count - 1];
    last_stage.background = terminator == "&";
    last_stage.auto_background_on_stop = terminator == "&^" || terminator == "&^!";
    last_stage.auto_background_on_stop_silent = terminator == "&^!";
    if (stage_count == 1 && !direct) {
        pipeline_stages.push_back(std::move(single_stage));
    }
    const int status =
        direct ? dispatch_arguments(std::move(single_stage)) : run_pipeline(pipeline_stages);

    if (direct) {
        shell->executor->set_last_single_pipeline_status(status);
    }
    if (last_argument) {
        cjsh_env::set_underscore_variable(*last_argument);
    }
    return status;
}

int ShellScriptInterpreter::execute_source(const std::string& source, size_t first_line,
                                           bool aliases_expanded, bool skip_validation,
                                           bool sourced_file, bool input_text) {
    // Zsh reads the input of -c and eval as one unit.
    if (!aliases_expanded && config::is_zsh_mode() && !sourced_file &&
        (config::execute_command || eval_execution_depth)) {
        aliases_expanded = true;
        if (!shell->get_aliases().empty() && shell->get_shell_option(ShellOption::ExpandAliases)) {
            const auto expanded = parser->expand_aliases(source);
            if (expanded != source) {
                return execute_source(expanded, first_line, true, skip_validation, sourced_file,
                                      input_text);
            }
        }
    }
    ValidationScope validation_scope(skip_validation_mode, skip_validation);
    std::optional<BashCommandScope> command_scope;
    if (sourced_file) {
        (void)command_scope.emplace(*this);
    }
    tracks_bash_command_ =
        tracks_bash_command_ ||
        (config::uses_bash_variables() && source.find("BASH_COMMAND") != std::string::npos);
    struct InputScope {
        ShellScriptInterpreter& self;
        bool file;
        int previous_depth;
        pid_t previous_pid;
        bool previous_file;
        ~InputScope() {
            self.active_input_depth_ = previous_depth;
            self.input_pid_ = previous_pid;
            self.input_from_file_ = previous_file;
            if (file) {
                --self.sourced_file_depth;
            }
        }
    } input_scope{*this, sourced_file, std::exchange(active_input_depth_, block_depth() + 1),
                  input_pid_, input_from_file_};
    if (sourced_file) {
        ++sourced_file_depth;
    }
    if (sourced_file || eval_execution_depth) {
        input_pid_ = getpid();
        input_from_file_ = sourced_file;
    }
    const auto input_rules = [input_text, sourced_file] {
        auto rules = syntax::current_grammar_rules();
        if (input_text && !sourced_file && config::is_zsh_mode() && config::commands_from_stdin &&
            shell->get_interactive_mode()) {
            rules.comments = shell->get_shell_option(ShellOption::InteractiveComments);
        }
        return rules;
    };
    syntax::GrammarRules rules = input_rules();
    size_t base = 0;  // the offset in source of the text that the parser reads
    std::optional<syntax::Parser> tree;
    tree.emplace(std::string_view(source), syntax::with_runtime_extensions(rules));
    size_t begin = 0;
    size_t line = first_line;  // the number of source lines before begin
    int status = 0;
    // set -v writes each input line when the shell reads the line, before the commands of
    // the line run. A line that the shell read before the option came on is not written.
    size_t echoed = 0;  // the offset after the last line that the shell read
    const auto echo_input = [&](size_t end_offset) {
        const size_t to = std::min(end_offset, source.size());
        if (to <= echoed) {
            return;
        }
        const size_t from = std::exchange(echoed, to);
        if (!input_text || !shell->get_shell_option(ShellOption::Verbose)) {
            return;
        }
        std::string lines = source.substr(from, to - from);
        if (lines.back() != '\n') {
            lines.push_back('\n');
        }
        std::cerr << lines;
    };
    // The shell read the line of OFFSET to its end. A syntax error is in that line.
    const auto echo_line = [&](size_t offset) {
        const size_t newline = offset < source.size() ? source.find('\n', offset) : source.npos;
        echo_input(newline == source.npos ? source.size() : newline + 1);
    };
    // A quote that stays open makes the parser read to the end of the source.
    const auto echo_error = [&](size_t offset) {
        echo_line(std::max(offset, base + tree->offset()));
    };
    const auto parse_error_message = [&](const syntax::SyntaxError& error, size_t offset) {
        const auto prefix = std::string_view(source).substr(0, std::min(offset, source.size()));
        const size_t error_line =
            first_line + 1 + static_cast<size_t>(std::count(prefix.begin(), prefix.end(), '\n'));
        std::string message = "line " + std::to_string(error_line) + ": " + error.what();
        if (error.expected() == "'in'" && error.opener_offset() != static_cast<size_t>(-1)) {
            const size_t opener = std::min(base + error.opener_offset(), source.size());
            if (source.substr(opener, 4) == "case") {
                message += "; missing 'in' keyword";
            }
        }
        if (error.expected() == "'do'" && error.opener_offset() != static_cast<size_t>(-1)) {
            const size_t opener = std::min(base + error.opener_offset(), source.size());
            if (source.substr(opener, 3) == "for") {
                message += "; expected 'in' before the loop list";
            }
        }
        if (!get_error_source().empty()) {
            size_t opener_line = error_line;
            if (error.opener_offset() != static_cast<size_t>(-1)) {
                const size_t opener = std::min(base + error.opener_offset(), source.size());
                const auto opener_prefix = std::string_view(source).substr(0, opener);
                opener_line = first_line + 1 +
                              static_cast<size_t>(
                                  std::count(opener_prefix.begin(), opener_prefix.end(), '\n'));
            }
            message +=
                " (line " + std::to_string(opener_line) + ", source " + get_error_source() + ")";
        }
        return message;
    };
    for (;;) {
        std::optional<syntax::List> command;
        size_t end = 0;
        try {
            command = tree->next_complete_command();
            end = base + tree->offset();
        } catch (const syntax::FatalSyntaxError& error) {
            echo_error(base + error.offset());
            print_error({ErrorType::SYNTAX_ERROR,
                         "",
                         parse_error_message(error, base + error.offset()),
                         {}});
            return config::syntax_error_status(sourced_file);
        } catch (const syntax::SyntaxError& error) {
            const size_t failed = base + error.offset();
            echo_error(failed);
            const size_t opener = error.opener_offset() == static_cast<size_t>(-1)
                                      ? source.size()
                                      : std::min(base + error.opener_offset(), source.size());
            std::string_view header =
                std::string_view(source).substr(opener, std::min(failed, source.size()) - opener);
            const bool starts_if =
                header.size() >= 2 && header.substr(0, 2) == "if" &&
                (header.size() == 2 || std::isspace(static_cast<unsigned char>(header[2])));
            if (starts_if) {
                header.remove_prefix(2);
            }
            const bool missing_if_condition =
                error.expected() == "'then'" && starts_if &&
                std::all_of(header.begin(), header.end(),
                            [](char ch) { return std::isspace(static_cast<unsigned char>(ch)); });
            // An alias can supply a keyword or a parenthesis. The lines up to the error
            // run again with their aliases expanded, as in the legacy executor.
            if (!aliases_expanded && !shell->get_aliases().empty() &&
                (config::is_posix_mode() || shell->get_shell_option(ShellOption::ExpandAliases))) {
                size_t stop = std::min(source.find('\n', failed), source.size());
                std::string text = source.substr(begin, stop - begin);
                std::string expanded = parser->expand_aliases(text);
                // An alias can leave the command open, as alias s=';;' does in a case
                // command. The next lines then continue it.
                while (expanded != text && stop < source.size() &&
                       !syntax::CompletenessCheck().complete(
                           expanded, syntax::with_runtime_extensions(rules))) {
                    stop = std::min(source.find('\n', stop + 1), source.size());
                    text = source.substr(begin, stop - begin);
                    expanded = parser->expand_aliases(text);
                }
                bool parses = expanded != text;
                try {
                    syntax::Parser probe(expanded, syntax::with_runtime_extensions(rules));
                    while (parses && probe.next_complete_command()) {
                    }
                } catch (const syntax::SyntaxError&) {
                    parses = false;
                }
                if (parses) {
                    echo_line(stop);
                    status = execute_source(expanded, line, true, skip_validation);
                    if (control_flow.pending() || cjsh_env::exit_requested() ||
                        input_stop_depth == block_depth() + 1 ||
                        shell_script_interpreter::detail::is_terminating_signal_exit_code(status) ||
                        parameter_expansion_failed() || stop == source.size()) {
                        return status;
                    }
                    line += static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
                    begin = stop;
                    base = begin;
                    tree.emplace(std::string_view(source).substr(base),
                                 syntax::with_runtime_extensions(rules));
                    continue;
                }
            }
            // No part of the complete command that has the error runs, as in Bash.
            if (config::is_posix_mode() && !get_error_source().empty() && missing_if_condition &&
                error.opener_offset() != static_cast<size_t>(-1)) {
                const auto opener_prefix = std::string_view(source).substr(0, opener);
                const size_t opener_line = first_line + 1 +
                                           static_cast<size_t>(std::count(
                                               opener_prefix.begin(), opener_prefix.end(), '\n'));
                const std::string location = " (line " + std::to_string(opener_line) + ", source " +
                                             get_error_source() + ")";
                print_error(
                    {ErrorType::SYNTAX_ERROR,
                     "",
                     "[SYN004] 'if' statement missing condition and 'then' keyword" + location,
                     {}});
            } else {
                print_error({ErrorType::SYNTAX_ERROR, "", parse_error_message(error, failed), {}});
            }
            const bool eval_or_dot = eval_execution_depth != 0 || sourced_file_depth != 0;
            const int syntax_status = config::syntax_error_status(sourced_file);
            if (eval_or_dot && config::is_posix_mode()) {
                // The error belongs to eval or dot. The command prefix removes the exit.
                const int result = posix_eval_syntax_error(2);
                return cjsh_env::exit_requested() ? stop_input(result) : result;
            }
            const bool missing_redirection_target =
                error.expected().rfind("a word after '", 0) == 0;
            if (missing_redirection_target && eval_or_dot) {
                return syntax_status;
            }
            // A trap action with a syntax error does not end a shell outside POSIX mode.
            if (block_depth() == 0 && (config::is_posix_mode() || !trap_manager_action_running())) {
                return stop_input(cjsh_env::script_error_exit(syntax_status));
            }
            if (config::is_posix_mode()) {
                return stop_input(cjsh_env::posix_error_exit(2));
            }
            return syntax_status;
        }
        if (!command) {
            echo_input(source.size());
            return status;
        }
        const std::string_view view = std::string_view(source).substr(base);
        const size_t text_line = line;
        line += static_cast<size_t>(std::count(source.begin() + static_cast<std::ptrdiff_t>(begin),
                                               source.begin() + static_cast<std::ptrdiff_t>(end),
                                               '\n'));
        input_stop_depth = 0;
        auto text = std::string_view(source).substr(begin, end - begin);
        // An alias that a command defines first applies to the next complete command.
        std::string expanded;
        const bool preexpand_aliases =
            config::is_posix_mode() || (config::shell_dialect() != config::ShellDialect::Cjsh &&
                                        shell->get_shell_option(ShellOption::ExpandAliases));
        if (!aliases_expanded && preexpand_aliases && !shell->get_aliases().empty()) {
            expanded = parser->expand_aliases(std::string(text));
            // An alias can leave the command open, as alias a= does before "| a". The
            // next complete command then continues it.
            syntax::CompletenessCheck check;
            while (expanded != text &&
                   !check.complete(expanded, syntax::with_runtime_extensions(rules))) {
                std::optional<syntax::List> next;
                try {
                    next = tree->next_complete_command();
                } catch (const syntax::SyntaxError&) {
                    break;
                }
                if (!next) {
                    break;
                }
                const size_t next_end = base + tree->offset();
                line += static_cast<size_t>(
                    std::count(source.begin() + static_cast<std::ptrdiff_t>(end),
                               source.begin() + static_cast<std::ptrdiff_t>(next_end), '\n'));
                end = next_end;
                text = std::string_view(source).substr(begin, end - begin);
                expanded = parser->expand_aliases(std::string(text));
                check.reset();
            }
        }
        echo_input(end);
        if (!expanded.empty() && expanded != text) {
            status = execute_source(expanded, text_line, true);
        } else {
            const auto previous_source =
                std::exchange(expanded_alias_source, aliases_expanded ? view.data() : nullptr);

            list_abort_ = false;
            status = execute_tree_list(*command, view, begin - base, text_line, true);
            list_abort_ = false;
            expanded_alias_source = previous_source;
        }
        begin = end;
        if (control_flow.pending() || cjsh_env::exit_requested() ||
            input_stop_depth == block_depth() + 1 ||
            shell_script_interpreter::detail::is_terminating_signal_exit_code(status) ||
            parameter_expansion_failed()) {
            return status;
        }
        // cjshopt dialect and shopt can change the grammar for the next command.
        const syntax::GrammarRules current = input_rules();
        if (std::memcmp(&current, &rules, sizeof(rules)) != 0) {
            rules = current;
            base = begin;
            tree.emplace(std::string_view(source).substr(base),
                         syntax::with_runtime_extensions(rules));
        }
    }
}

std::string ShellScriptInterpreter::expand_substitutions(std::string text) {
    expand_here_document(text);
    return text;
}

// Run the ERR trap after a command that returned status. True when errexit ends the shell.
bool ShellScriptInterpreter::failure_stops_shell(int status) {
    if (status == 0) {
        return false;
    }
    // Bash skips the trap after an expansion error. After an arithmetic error it also
    // ignores errexit and continues at the next line.
    const bool line_dropped = list_abort_;
    if (!line_dropped || !config::is_bash_mode()) {
        // Zsh runs ERR once for a failure that propagates through function calls.
        if (!zsh_err_handled_ && !shell->errexit_suppressed()) {
            zsh_err_handled_ = trap_manager_execute_err_trap(status) && config::is_zsh_mode();
        }
        list_abort_ = line_dropped;
    } else if (arithmetic_abort_) {
        return false;
    }
    return shell->should_abort_on_nonzero_exit(status);
}

ShellScriptInterpreter::BashCommandScope::BashCommandScope(ShellScriptInterpreter& interpreter)
    : interpreter_(interpreter), saved_(interpreter.variable_manager.bash_command()) {
}

ShellScriptInterpreter::BashCommandScope::~BashCommandScope() {
    interpreter_.variable_manager.set_bash_command(std::move(saved_));
}

namespace {

bool is_expansion_region(const syntax::Region& region, std::string_view text) {
    switch (region.kind) {
        case syntax::RegionKind::Parameter:
        case syntax::RegionKind::CommandSubstitution:
        case syntax::RegionKind::Backquote:
        case syntax::RegionKind::ProcessSubstitution:
            return true;
        case syntax::RegionKind::Arithmetic:
            // The (( )) command is literal text. Only $(( )) expands.
            return text[region.span.begin] == '$';
        default:
            return false;
    }
}

[[noreturn]] void throw_unclosed_expansion(const syntax::Region& region) {
    switch (region.kind) {
        case syntax::RegionKind::Parameter:
            throw syntax::SyntaxError("unterminated parameter expansion: missing '}'",
                                      region.span.begin);
        case syntax::RegionKind::Backquote:
            throw syntax::SyntaxError("unterminated backquote", region.span.begin);
        default:
            throw syntax::SyntaxError("unexpected end of file (expected ')')", region.span.begin);
    }
}

// Return TEXT with the unclosed quote or escape at BEGIN closed as bash closes it in
// shell-expand-line. Bash drops the last character of an unclosed '...' or "...".
// After a literal $, it keeps the text, and the $ stays literal. A backslash at the
// end escapes nothing and goes away.
std::string close_unclosed_region(const std::string& text, const syntax::Region& region,
                                  bool literal_dollar) {
    const size_t begin = region.span.begin;
    switch (region.kind) {
        case syntax::RegionKind::Escape:
            return text.substr(0, begin);
        case syntax::RegionKind::SingleQuoted: {
            std::string content = text.substr(begin + 1);
            if (!content.empty()) {
                content.pop_back();
            }
            return text.substr(0, begin + 1) + content + "'";
        }
        case syntax::RegionKind::DollarSingleQuoted:
            // The $ becomes literal, and the next ' starts a plain single quote.
            if (text.find('\'', begin + 2) == std::string::npos) {
                return text.substr(0, begin) + "\\" + text.substr(begin) + "'";
            }
            return text.substr(0, begin) + "\\" + text.substr(begin);
        default: {
            std::string content = text.substr(begin + 1);
            if (!literal_dollar && !content.empty()) {
                content.pop_back();
            }
            const size_t last = content.find_last_not_of('\\');
            const size_t backslashes = content.size() - (last == std::string::npos ? 0 : last + 1);
            if (backslashes % 2 != 0) {
                content.pop_back();
            }
            std::string closed =
                literal_dollar ? text.substr(0, begin - 1) + "\\$" : text.substr(0, begin);
            closed += '"' + content + '"';
            // A construct that the quote cuts or leaves open is an error, as in bash.
            for (const auto& inner : syntax::scan_words(closed).regions) {
                if (inner.span.begin > closed.size() - content.size() - 2 && !inner.closed &&
                    is_expansion_region(inner, closed)) {
                    throw_unclosed_expansion(inner);
                }
            }
            return closed;
        }
    }
}

// Return the line as the source of one word, as bash reads it in shell-expand-line.
// Each character outside quotes and expansions becomes literal. With TILDE_PREFIX, a ~
// at the start stays a tilde prefix. Throw syntax::SyntaxError for an unclosed expansion.
std::string literal_word_source(std::string text, bool tilde_prefix) {
    for (;;) {
        std::string word;
        size_t pos = 0;
        const auto append_literal = [&](size_t end) {
            for (; pos < end; ++pos) {
                const auto ch = static_cast<unsigned char>(text[pos]);
                if (ch == '\n') {
                    word += "'\n'";
                } else if (std::isalnum(ch) != 0 || ch >= 0x80 ||
                           (ch == '~' && pos == 0 && tilde_prefix)) {
                    word += static_cast<char>(ch);
                } else {
                    word += '\\';
                    word += static_cast<char>(ch);
                }
            }
        };
        std::optional<std::string> rewritten;
        for (const auto& region : syntax::scan_words(text).regions) {
            const size_t begin = region.span.begin;
            if (begin < pos) {
                continue;
            }
            const bool expansion = is_expansion_region(region, text);
            const bool quote = region.kind == syntax::RegionKind::Escape ||
                               region.kind == syntax::RegionKind::SingleQuoted ||
                               region.kind == syntax::RegionKind::DollarSingleQuoted ||
                               region.kind == syntax::RegionKind::DoubleQuoted;
            const bool literal_dollar = region.kind == syntax::RegionKind::DoubleQuoted &&
                                        begin > pos && text[begin - 1] == '$';
            if (!region.closed && expansion) {
                throw_unclosed_expansion(region);
            }
            if (!region.closed && quote) {
                rewritten = close_unclosed_region(text, region, literal_dollar);
                break;
            }
            if (region.kind == syntax::RegionKind::Comment) {
                // In one word, # is literal and the rest of the line expands.
                append_literal(begin + 1);
                return word + literal_word_source(text.substr(pos), false);
            }
            if (!expansion && !quote) {
                // The inner regions of the other constructs still expand.
                continue;
            }
            // As in bash, $"..." expands as "...".
            append_literal(literal_dollar ? begin - 1 : begin);
            word.append(text, begin, region.span.end - begin);
            pos = region.span.end;
        }
        if (rewritten) {
            text = std::move(*rewritten);
            continue;
        }
        append_literal(text.size());
        return word;
    }
}

}  // namespace

std::optional<std::string> ShellScriptInterpreter::expand_line_as_word(std::string_view line) {
    std::string source;
    syntax::List list;
    try {
        source = ": " + literal_word_source(std::string(line), true);
        list = syntax::parse_program(source, syntax::current_grammar_rules());
    } catch (const syntax::SyntaxError& error) {
        print_error({ErrorType::SYNTAX_ERROR, "", error.what(), {}});
        set_last_status(1);
        return std::nullopt;
    }
    if (list.items.size() != 1 || list.items.front().and_or.pipelines.size() != 1 ||
        list.items.front().and_or.pipelines.front().commands.size() != 1) {
        return std::nullopt;
    }
    const syntax::Command& command = list.items.front().and_or.pipelines.front().commands.front();
    if (command.kind != syntax::CommandKind::Simple || command.words.size() != 2 ||
        !command.assignments.empty() || !command.redirections.empty()) {
        return std::nullopt;
    }

    // The printf arguments give each process substitution the path of its pipe.
    Command printf_command;
    printf_command.args = {"builtin", "printf", "%s\\0"};
    const size_t first_field = printf_command.args.size();
    {
        struct NoglobScope {
            bool previous;
            ~NoglobScope() {
                shell->set_shell_option(ShellOption::Noglob, previous);
            }
        } noglob{shell->get_shell_option(ShellOption::Noglob)};
        shell->set_shell_option(ShellOption::Noglob, true);
        pending_assignment_exit_status.reset();
        try {
            expand_word_fields(command.words[1], source, printf_command.args,
                               &printf_command.process_substitutions);
        } catch (const std::runtime_error& error) {
            // Report the error as a command with this word reports it.
            set_last_status(handle_runtime_exception(error));
            return std::nullopt;
        }
    }
    // As in bash, $? is the status of the last command substitution.
    if (pending_assignment_exit_status) {
        set_last_status(*std::exchange(pending_assignment_exit_status, std::nullopt));
    }

    std::vector<std::string> fields(printf_command.args.begin() + first_field,
                                    printf_command.args.end());
    if (!printf_command.process_substitutions.empty()) {
        // As in bash, each process substitution runs, and its path replaces it.
        const auto captured = exec_utils::execute_with_stdout_capture(
            [&] { return shell->executor->execute_pipeline({printf_command}); }, false);
        if (captured.exit_code != 0) {
            return std::nullopt;
        }
        fields.clear();
        for (size_t begin = 0; begin < captured.output.size();) {
            const size_t end = captured.output.find('\0', begin);
            if (end == std::string::npos) {
                break;
            }
            fields.push_back(captured.output.substr(begin, end - begin));
            begin = end + 1;
        }
    }
    std::string expanded;
    for (const auto& field : fields) {
        if (&field != &fields.front()) {
            expanded += ' ';
        }
        expanded += field;
    }
    return expanded;
}

int ShellScriptInterpreter::execute_eval(const std::string& source) {
    if (cjsh_env::stack_nearly_exhausted()) {
        throw InterpreterError("eval: maximum nesting depth exceeded",
                               InterpreterError::Kind::Nesting);
    }
    ++eval_execution_depth;
    struct EvalScope {
        size_t& depth;
        ~EvalScope() {
            --depth;
        }
    } scope{eval_execution_depth};
    const BashCommandScope command_scope(*this);
    // Bash counts the lines from the line of eval. Zsh starts at 1.
    const size_t line = config::is_bash_mode() ? ActiveLineScope::current_line() : 0;
    // With set -v, Bash also writes the text that eval reads. Zsh does not.
    return execute_source(source, line > 0 ? line - 1 : 0, false, false, false,
                          config::is_bash_mode());
}

bool ShellScriptInterpreter::run_debug_trap() {
    return !trap_manager_has_active_debug_trap() || trap_manager_execute_debug_trap() == 0 ||
           !shell->get_shell_option(ShellOption::Extdebug);
}

// Set BASH_COMMAND and run the DEBUG trap for each command that the pipeline itself starts. A
// loop and a case command do this in execute_compound. Return false to skip the pipeline.
bool ShellScriptInterpreter::announce_pipeline(const syntax::Pipeline& pipeline,
                                               std::string_view source, std::string_view terminator,
                                               size_t pipeline_line) {
    const bool tracks = tracks_bash_command_ && !trap_manager_action_running();
    if (!tracks && !trap_manager_has_active_debug_trap()) {
        return true;
    }
    if (config::is_zsh_mode()) {
        return run_debug_trap();
    }
    const bool alone = pipeline.commands.size() == 1 && terminator.empty();
    bool proceed = true;
    for (const auto& command : pipeline.commands) {
        const bool simple = command.kind == syntax::CommandKind::Simple;
        const bool condition = command.kind == syntax::CommandKind::Test ||
                               command.kind == syntax::CommandKind::Arithmetic;
        // Bash sets the text of a subshell only for the ERR trap.
        if (tracks && (simple || condition ||
                       (command.kind == syntax::CommandKind::Subshell && alone &&
                        trap_manager_has_active_err_trap()))) {
            variable_manager.set_bash_command(syntax::print_command(command, source));
        }
        if (simple || (condition && alone)) {
            const size_t line =
                pipeline_line + count_lines(source, pipeline.span.begin, command.span.begin);
            ActiveLineScope scope(line + 1, source, command.span.begin);
            proceed = run_debug_trap() && proceed;
        }
    }
    return proceed;
}

namespace cjsh::tree_detail {

std::optional<TildePrefix> tilde_prefix(const syntax::Word& word, std::string_view source) {
    // In Bash, a colon ends the prefix in each word. POSIX has this rule only for assignments.
    const std::string_view prefix_end = config::is_bash_mode() ? "/:" : "/";
    if (word.parts.empty() || word.parts.front().kind != syntax::WordPartKind::Literal) {
        return std::nullopt;
    }
    const auto part_literal = [&](const syntax::WordPart& part) -> std::string_view {
        return !part.generated_text().empty()
                   ? part.generated_text()
                   : source.substr(part.span.begin, part.span.end - part.span.begin);
    };
    const auto first = part_literal(word.parts.front());
    if (first.empty() || first.front() != '~') {
        return std::nullopt;
    }
    if (!config::is_posix_mode() && word.parts.front().generated_text().empty()) {
        const std::string_view raw = source.substr(word.parts.front().span.begin,
                                                   word.span.end - word.parts.front().span.begin);
        const size_t continuation = raw.find("\\\n");
        const size_t slash = raw.find('/');
        if (continuation != std::string_view::npos &&
            (slash == std::string_view::npos || continuation < slash) &&
            (continuation != 1 || continuation + 2 >= raw.size() || raw[continuation + 2] != '/')) {
            return std::nullopt;
        }
    }
    TildePrefix prefix;
    bool native_continuation = false;
    for (size_t i = 0; i < word.parts.size(); ++i) {
        const auto& part = word.parts[i];
        const auto text = part.kind == syntax::WordPartKind::Literal
                              ? part_literal(part)
                              : source.substr(part.span.begin, part.span.end - part.span.begin);
        if (part.kind == syntax::WordPartKind::Literal) {
            if (native_continuation && (text.empty() || text.front() != '/')) {
                return std::nullopt;
            }
            native_continuation = false;
            const size_t slash = text.find_first_of(prefix_end);
            const size_t end = slash == std::string_view::npos ? text.size() : slash;
            prefix.text.append(text.substr(0, end));
            if (slash != std::string_view::npos) {
                if (!part.generated_text().empty()) {
                    return std::nullopt;
                }
                prefix.suffix_part = i;
                prefix.suffix_offset = part.span.begin + slash;
                return prefix;
            }
            continue;
        }
        if (part.kind == syntax::WordPartKind::Escape && text == "\\\n" &&
            (config::is_posix_mode() || prefix.text == "~")) {
            native_continuation = !config::is_posix_mode();
            continue;
        }
        // Only the native dialect ends the prefix at an escaped slash. Bash keeps ~\/.
        if (part.kind == syntax::WordPartKind::Escape && text == "\\/" &&
            !config::is_posix_mode() && !config::is_bash_mode()) {
            prefix.suffix_part = i;
            prefix.suffix_offset = part.span.begin;
            return prefix;
        }
        return std::nullopt;
    }
    prefix.suffix_part = word.parts.size();
    prefix.suffix_offset = word.span.end;
    return prefix;
}

syntax::Word word_after_tilde_prefix(const syntax::Word& word, const TildePrefix& prefix) {
    syntax::Word rest;
    rest.span = {prefix.suffix_offset, word.span.end};
    for (size_t i = prefix.suffix_part; i < word.parts.size(); ++i) {
        if (word.parts[i].span.end <= prefix.suffix_offset) {
            continue;
        }
        rest.parts.push_back(word.parts[i]);
        if (i == prefix.suffix_part && rest.parts.back().span.begin < prefix.suffix_offset) {
            rest.parts.back().span.begin = prefix.suffix_offset;
        }
    }
    return rest;
}

// POSIX.1-2024: before a slash, a home that ends with a slash loses that slash.
std::optional<std::string> tilde_home(std::string_view prefix, bool slash_follows) {
    auto home = home_of_prefix(prefix);
    if (home && slash_follows && config::is_posix_mode() && !home->empty() && home->back() == '/') {
        home->pop_back();
    }
    return home;
}

std::optional<std::string> tilde_home(const TildePrefix& prefix, std::string_view source) {
    return tilde_home(prefix.text,
                      prefix.suffix_offset < source.size() && source[prefix.suffix_offset] == '/');
}

}  // namespace cjsh::tree_detail

namespace {

std::optional<std::string> home_of_prefix(std::string_view prefix) {
    if (prefix == "~") {
        if (cjsh_env::shell_variable_is_set("HOME")) {
            return cjsh_env::get_shell_variable_value("HOME");
        }
        const auto& home = cjsh_filesystem::g_user_home_path();
        return home.empty() ? std::nullopt : std::optional<std::string>(home.string());
    }
    if (!config::is_posix_mode() && (prefix == "~+" || prefix == "~-")) {
        const char* name = prefix == "~+" ? "PWD" : "OLDPWD";
        if (cjsh_env::shell_variable_is_set(name)) {
            return cjsh_env::get_shell_variable_value(name);
        }
        return std::nullopt;
    }
    // As in Bash, ~N and ~+N count from the start of the directory stack, and ~-N from the end.
    const size_t sign = prefix.size() > 1 && (prefix[1] == '+' || prefix[1] == '-') ? 2 : 1;
    int index = 0;
    if (!config::is_posix_mode() && prefix.size() > sign && std::isdigit(prefix[sign]) != 0 &&
        numeric_utils::parse_int_strict(prefix.substr(sign), index)) {
        const auto& stack = shell->get_directory_stack();
        const auto entry = static_cast<size_t>(index);
        if (entry > stack.size()) {
            return std::nullopt;
        }
        // The current directory comes first. The last element of the stack follows it.
        const size_t below = prefix[1] == '-' ? entry : stack.size() - entry;
        return below == stack.size() ? shell->get_builtins()->get_current_directory()
                                     : stack[below];
    }
    if (prefix.size() > 1) {
        if (const passwd* entry = getpwnam(std::string(prefix.substr(1)).c_str())) {
            return entry->pw_dir;
        }
    }
    return std::nullopt;
}

// True when a parameter can select its operand, as ${parameter-word} and ${parameter+word} do.
// Only such an expansion calls its operand callback.
bool may_select_operand(std::string_view text) {
    return text.find_first_of("+-") != std::string_view::npos;
}

// True when a parameter can select an operand that holds a tilde. In an assignment value, only
// such an operand needs the callback: each colon of the operand can start a tilde prefix.
bool operand_may_hold_tilde(std::string_view text) {
    return text.find('~') != std::string_view::npos && may_select_operand(text);
}

}  // namespace

std::vector<ShellScriptInterpreter::PromptExpansion> ShellScriptInterpreter::expand_prompt(
    std::string_view text) {
    std::vector<PromptExpansion> values;
    const auto saved_status = pending_assignment_exit_status;
    const int last_status = pipeline_status_utils::last_status();
    try {
        syntax::Parser reader(text,
                              syntax::with_runtime_extensions(syntax::current_grammar_rules()));
        for (const auto& part : reader.prompt_expansions()) {
            std::string value;
            if (!expand_value_part(part, text, true, value)) {
                break;
            }
            values.push_back({part.span, std::move(value)});
        }
    } catch (const std::runtime_error&) {
        // Keep invalid expressions visible so the user can correct PS1.
    }
    pending_assignment_exit_status = saved_status;
    (void)set_last_status(last_status);
    return values;
}

void ShellScriptInterpreter::expand_here_document(std::string& body, std::string_view source) {
    if (body.find_first_of("$`\\") == std::string::npos) {
        return;
    }
    const ExpandedAliasCopy copy(expanded_alias_source, source, body);
    syntax::Parser reader(body, syntax::with_runtime_extensions(syntax::current_grammar_rules()));
    const auto word = reader.here_document_word();
    std::string expanded;
    expanded.reserve(body.size());
    for (const auto& part : word.parts) {
        if (!expand_value_part(part, body, true, expanded)) {
            if (parameter_expansion_failed()) {
                return;
            }
            throw InterpreterError("invalid here-document expansion");
        }
    }
    body = std::move(expanded);
}

bool ShellScriptInterpreter::expand_value_part(const syntax::WordPart& part,
                                               std::string_view source, bool quoted,
                                               std::string& out, bool escape_slash) {
    if (&part == skipped_part_) {
        return true;
    }
    const std::string_view text = source.substr(part.span.begin, part.span.end - part.span.begin);
    switch (part.kind) {
        case syntax::WordPartKind::Literal:
            out.append(text);
            return true;
        case syntax::WordPartKind::Escape:
            out.append(escape_value(text));
            return true;
        case syntax::WordPartKind::SingleQuoted:
            if (escape_slash) {
                for (size_t i = 1; i + 1 < text.size(); ++i) {
                    if (text[i] == '\\' && text[i + 1] == '/') {
                        ++i;
                    }
                    out += text[i];
                }
                return true;
            }
            out.append(text.substr(1, text.size() - 2));
            return true;
        case syntax::WordPartKind::DollarSingleQuoted:
            if (quoted) {
                return false;
            }
            out.append(decode_ansi_c_escapes(text.substr(2, text.size() - 3), true));
            return true;
        case syntax::WordPartKind::DoubleQuoted: {
            // The text between the expansions keeps each backslash that does not
            // quote $, `, ", \, or a newline.
            size_t pos = part.span.begin + 1;
            const size_t end = part.span.end - 1;
            const auto& children = part.parts();
            size_t next_part = 0;
            while (pos < end) {
                if (next_part < children.size() && children[next_part].span.begin == pos) {
                    if (!expand_value_part(children[next_part], source, true, out)) {
                        return false;
                    }
                    pos = children[next_part++].span.end;
                    continue;
                }
                const char ch = source[pos];
                if (ch == '\\' && pos + 1 < end &&
                    ((escape_slash && source[pos + 1] == '/') ||
                     std::string_view("$`\"\\\n").find(source[pos + 1]) !=
                         std::string_view::npos)) {
                    if (source[pos + 1] != '\n') {
                        out += source[pos + 1];
                    }
                    pos += 2;
                    continue;
                }
                out += ch;
                ++pos;
            }
            return true;
        }
        case syntax::WordPartKind::ExtendedGlob: {
            out += '(';
            size_t pos = part.span.begin + 1;
            const size_t end = part.span.end - 1;
            for (const auto& child : part.parts()) {
                out.append(source.substr(pos, child.span.begin - pos));
                if (!expand_value_part(child, source, quoted, out)) {
                    return false;
                }
                pos = child.span.end;
            }
            out.append(source.substr(pos, end - pos));
            out += ')';
            return true;
        }
        case syntax::WordPartKind::Parameter:
            return expand_parameter_value(part, source, quoted, {}, out);
        case syntax::WordPartKind::Arithmetic: {
            long long value = 0;
            std::string decimal;
            if (!evaluate_arithmetic_part(part, source, value, false, &decimal)) {
                return false;
            }
            if (!decimal.empty()) {
                out += decimal;
                return true;
            }
            char buffer[32];
            const auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
            if (ec == std::errc{}) {
                out.append(buffer, static_cast<size_t>(ptr - buffer));
            } else {
                out += std::to_string(value);
            }
            return true;
        }
        case syntax::WordPartKind::CommandSubstitution:
        case syntax::WordPartKind::Backquote: {
            const auto* substitution = std::get_if<syntax::WordPart::Substitution>(&part.payload);
            if (!substitution) {
                return false;
            }
            const auto record_substitution_status = [this](int status) {
                pending_assignment_exit_status = status;
                // As in bash, $? in the rest of the command is the status of the substitution.
                if (!config::is_posix_mode()) {
                    (void)set_last_status(status);
                }
            };
            const bool backquote = part.kind == syntax::WordPartKind::Backquote;
            const std::string_view body_source = backquote ? substitution->text : source;
            const ExpandedAliasCopy copy(expanded_alias_source, source,
                                         backquote ? body_source : std::string_view());
            const size_t body_begin = backquote ? 0 : part.span.begin;
            const size_t active_line = ActiveLineScope::line_at(source, part.span.begin);
            const std::string_view body_text = substitution_text(part, source);
            const SubstitutionRead body_read = substitution_read(*substitution->body, body_text);
            const auto run_body = [&] {
                return run_substitution_body(body_read, *substitution->body, body_source,
                                             body_begin, active_line ? active_line - 1 : 0,
                                             body_text);
            };
            if (!backquote && substitution->no_fork) {
                std::string value;
                const int status = execute_nofork_substitution(*substitution, run_body, value);
                check_expansion_signals();
                record_substitution_status(status);
                out += value;
                return true;
            }
            exec_utils::CommandOutput captured{"", -1, false, ""};
            const bool parsed = body_read == SubstitutionRead::Tree;
            if (parsed && try_input_redirection_substitution(*substitution->body, body_source,
                                                             captured.output, captured.exit_code)) {
                captured.success = true;
            } else if (parsed && !backquote &&
                       !(config::is_zsh_mode() && trap_manager_has_active_debug_trap()) &&
                       (try_inline_substitution(*substitution->body, body_source, captured.output,
                                                captured.exit_code) ||
                        try_spawn_substitution(*substitution->body, body_source, captured.output,
                                               captured.exit_code))) {
                captured.success = true;
            } else {
                captured = exec_utils::execute_with_stdout_capture(
                    [&] {
                        shell->set_shell_option(ShellOption::Verbose, false);
                        if (config::is_bash_mode() &&
                            !shell->get_shell_option(ShellOption::InheritErrexit)) {
                            shell->set_shell_option(ShellOption::Errexit, false);
                        }
                        subshell_tail_exec_allowed_ = true;
                        ++substitution_depth;
                        const int status = run_body();
                        subshell_tail_exec_allowed_ = false;
                        std::cout.flush();
                        std::cerr.flush();
                        std::clog.flush();
                        (void)std::fflush(nullptr);
                        return read_exit_code_or(status);
                    },
                    false);
            }
            check_expansion_signals();
            record_substitution_status(captured.exit_code < 0 ? 1 : captured.exit_code);
            out += substitution_output(std::move(captured.output));
            return true;
        }
        default:
            return false;
    }
}

std::string ShellScriptInterpreter::expand_redirection_target(const syntax::Word& target,
                                                              std::string_view source,
                                                              std::string_view op) {
    if (op == "<<<" || config::is_posix_mode()) {
        const auto tilde = tilde_prefix(target, source);
        const auto home = tilde ? tilde_home(*tilde, source) : std::nullopt;
        // The target expands as a word without its tilde prefix, after the home.
        return home ? *home +
                          expand_match_word(word_after_tilde_prefix(target, *tilde), source, false)
                    : expand_match_word(target, source, false);
    }
    // Like Bash, split the target and expand a glob in it. More than one word is an error.
    // Only Bash also expands a glob after >& and <&. Native mode uses a glob when one path
    // matches. POSIX allows an interactive shell no more than that.
    const bool duplicate = op == ">&" || op == "<&";
    std::vector<std::string> fields;
    expand_word_fields(target, source, fields, nullptr,
                       config::is_bash_mode() ? Pathnames::All
                       : duplicate            ? Pathnames::Off
                                              : Pathnames::OneMatch);
    if (fields.size() == 1) {
        return std::move(fields.front());
    }
    if (!parameter_expansion_failed()) {
        throw InterpreterError(
            std::string(source.substr(target.span.begin, target.span.end - target.span.begin)) +
                ": ambiguous redirect",
            InterpreterError::Kind::Command);
    }
    return {};
}

std::string ShellScriptInterpreter::expand_match_word(const syntax::Word& word,
                                                      std::string_view source, bool pattern,
                                                      bool expand_tilde, bool escape_slash) {
    // A lone unquoted literal, such as a case pattern, expands to its own text.
    if (word.parts.size() == 1 && word.parts.front().kind == syntax::WordPartKind::Literal &&
        &word.parts.front() != skipped_part_) {
        const auto& part = word.parts.front();
        const std::string_view text =
            source.substr(part.span.begin, part.span.end - part.span.begin);
        if (!expand_tilde || text.empty() || text.front() != '~') {
            return std::string(text);
        }
    }
    std::string result;
    bool in_bracket = false;
    // Zsh groups and operators do not depend on extglob.
    const std::string_view active = config::is_zsh_mode() ? kZshPatternCharacters : "*?[]\\";
    const auto append = [&](const std::string& value, bool quoted) {
        bool escaped = false;
        for (const char ch : value) {
            if (pattern && quoted &&
                (active.find(ch) != std::string_view::npos ||
                 (in_bracket && std::string_view("-!^:.=").find(ch) != std::string_view::npos) ||
                 (config::extglob_enabled &&
                  std::string_view("+@!()|").find(ch) != std::string_view::npos))) {
                result += '\\';
            }
            result += ch;
            in_bracket = in_bracket || (!quoted && !escaped && ch == '[');
            escaped = !quoted && !escaped && ch == '\\';
        }
    };
    if (expand_tilde) {
        if (const auto prefix = tilde_prefix(word, source)) {
            if (const auto home = tilde_home(*prefix, source)) {
                append(*home, true);
                return result +
                       expand_match_word(word_after_tilde_prefix(word, *prefix), source, pattern);
            }
        }
    }
    const auto append_part = [&](const auto& self, const syntax::WordPart& part) -> void {
        if (part.kind == syntax::WordPartKind::ExtendedGlob) {
            result += '(';
            size_t pos = part.span.begin + 1;
            for (const auto& child : part.parts()) {
                result.append(source.substr(pos, child.span.begin - pos));
                self(self, child);
                pos = child.span.end;
            }
            result.append(source.substr(pos, part.span.end - pos - 1));
            result += ')';
            return;
        }
        std::string value;
        const std::string_view text =
            source.substr(part.span.begin, part.span.end - part.span.begin);
        if (pattern && part.kind == syntax::WordPartKind::Parameter && may_select_operand(text)) {
            (void)expand_parameter_value(
                part, source, false,
                [&](const syntax::Word& operand, const std::optional<std::string>& home) {
                    if (home) {
                        append(*home, true);
                    }
                    result += expand_match_word(operand, source, true);
                },
                value);
        } else {
            (void)expand_value_part(part, source, false, value, escape_slash);
        }
        const bool quoted =
            part.kind == syntax::WordPartKind::SingleQuoted ||
            part.kind == syntax::WordPartKind::DoubleQuoted ||
            part.kind == syntax::WordPartKind::DollarSingleQuoted ||
            part.kind == syntax::WordPartKind::Escape ||
            (config::is_zsh_mode() && pattern && part.kind == syntax::WordPartKind::Parameter &&
             !shell->get_shell_option(ShellOption::GlobSubst));
        append(value, quoted);
    };
    for (const auto& part : word.parts) {
        append_part(append_part, part);
    }
    return result;
}

bool ShellScriptInterpreter::expand_word_value(const syntax::Word& word, std::string_view source,
                                               size_t begin, std::string& out) {
    // An assignment value expands a tilde prefix at its start and after each
    // unquoted colon (POSIX, Bash 5.3). The prefix ends at / or :.
    const size_t value_start = out.size();
    // False when an expansion or a quoted part stands directly before the literal. Then the
    // first character of the literal does not start the value or follow an unquoted colon,
    // also when the part before it gave no text: a=${empty}~ keeps the tilde.
    bool literal_before = true;
    const auto append_literal = [&](std::string_view text, bool last_part) {
        for (size_t i = 0; i < text.size();) {
            const bool after_colon =
                i > 0 ? text[i - 1] == ':'
                      : literal_before && out.size() > value_start && out.back() == ':';
            const bool leading =
                literal_before && out.size() == value_start && skipped_part_ == nullptr;
            if (text[i] == '~' && (leading || after_colon)) {
                const size_t stop = text.find_first_of("/:", i);
                const size_t end = stop == std::string_view::npos ? text.size() : stop;
                const auto home =
                    stop != std::string_view::npos || last_part
                        ? tilde_home(text.substr(i, end - i),
                                     stop != std::string_view::npos && text[end] == '/')
                        : std::nullopt;
                if (home) {
                    out += *home;
                    i = end;
                    continue;
                }
            }
            out += text[i++];
        }
    };
    for (size_t index = 0; index < word.parts.size(); ++index) {
        const syntax::WordPart& part = word.parts[index];
        const bool last_part = index + 1 == word.parts.size();
        if (part.span.end <= begin) {
            continue;
        }
        if (part.span.begin < begin) {
            // Only a literal holds the name and = of an assignment.
            if (part.kind != syntax::WordPartKind::Literal) {
                return false;
            }
            append_literal(source.substr(begin, part.span.end - begin), last_part);
            continue;
        }
        const auto part_text = source.substr(part.span.begin, part.span.end - part.span.begin);
        if (part.kind == syntax::WordPartKind::Literal) {
            append_literal(part_text, last_part);
            literal_before = true;
            continue;
        }
        // A line continuation gives no text and joins the literals on its two sides.
        if (part.kind != syntax::WordPartKind::Escape || part_text != "\\\n") {
            literal_before = false;
        }
        const bool expanded =
            part.kind == syntax::WordPartKind::Parameter && &part != skipped_part_ &&
                    operand_may_hold_tilde(
                        source.substr(part.span.begin, part.span.end - part.span.begin))
                ? expand_parameter_value(
                      part, source, false,
                      [&](const syntax::Word& operand, const std::optional<std::string>& home) {
                          // The operand is a part of the value, so each colon can start a prefix.
                          out += home.value_or("");
                          (void)expand_word_value(operand, source, operand.span.begin, out);
                      },
                      out)
                : expand_value_part(part, source, false, out);
        if (!expanded) {
            return false;
        }
    }
    return true;
}

namespace {

constexpr char kQuoteMarker = '\x1F';  // the pattern quotes the next character

// Builds the fields of one word. pattern holds the text with the quote marker
// before each quoted character, for pathname expansion.
class FieldBuilder {
   public:
    enum class Braces : std::uint8_t {
        None,
        Expand,
        Escaped
    };
    struct Field {
        std::string text;
        std::string pattern;
        std::vector<ProcessSubstitution> substitutions;
        bool glob = false;  // an unquoted character can match file names
        Braces braces = Braces::None;
    };

    explicit FieldBuilder(std::string_view ifs) {
        if (std::any_of(ifs.begin(), ifs.end(), [](unsigned char ch) { return ch >= 0x80; }) &&
            MB_CUR_MAX > 1) {
            std::mbstate_t state{};
            while (!ifs.empty()) {
                const size_t length = string_utils::character_length(ifs, state);
                ifs_characters_.push_back(ifs.substr(0, length));
                ifs.remove_prefix(length);
            }
        } else {
            for (const unsigned char ch : ifs) {
                ifs_bytes_[ch] = true;
            }
        }
    }

    // Append a literal to a pattern without enabling any of its metacharacters.
    static void quote(std::string& pattern, std::string_view text) {
        for (const char ch : text) {
            pattern += kQuoteMarker;
            pattern += ch;
        }
    }

    void quoted(std::string_view text, bool escaped_open = false) {
        if (escaped_open && field_.braces == Braces::None) {
            field_.braces = Braces::Escaped;
        }
        started_ = true;
        pending_ = false;
        field_.text.append(text);
        quote(field_.pattern, text);
    }

    // Append unquoted text that belongs to one field.
    void literal(std::string_view text) {
        if (text.empty()) {
            return;
        }
        started_ = true;
        pending_ = false;
        field_.text.append(text);
        if (field_.braces == Braces::None && text.find('{') != std::string_view::npos) {
            field_.braces = Braces::Expand;
        }
        field_.glob = field_.glob || syntax::may_have_zsh_pattern(text) ||
                      std::any_of(text.begin(), text.end(),
                                  [](char ch) { return ch == '*' || ch == '?' || ch == '['; });
        if (text.find(kQuoteMarker) == std::string_view::npos) {
            field_.pattern.append(text);
            return;
        }
        for (const char ch : text) {
            if (ch == kQuoteMarker) {
                // A literal marker must not quote the next character.
                field_.pattern += kQuoteMarker;
            }
            field_.pattern += ch;
        }
    }

    // The result of an unquoted expansion. IFS splits it into fields. Each
    // non-whitespace IFS character and the IFS whitespace next to it end one field.
    void expansion(std::string_view text, bool split_fields = true) {
        const bool protect_globs =
            config::is_zsh_mode() && !shell->get_shell_option(ShellOption::GlobSubst);
        const auto append = [&](std::string_view value) {
            if (!value.empty()) {
                if (protect_globs) {
                    quoted(value);
                } else {
                    literal(value);
                }
            }
        };
        if (!split_fields) {
            append(text);
            return;
        }
        size_t begin = 0;
        const auto split = [&](size_t offset, size_t length) {
            append(text.substr(begin, offset - begin));
            delimiter(text.substr(offset, length));
            begin = offset + length;
        };
        if (ifs_characters_.empty()) {
            for (size_t i = 0; i < text.size(); ++i) {
                if (ifs_bytes_[static_cast<unsigned char>(text[i])]) {
                    split(i, 1);
                }
            }
        } else {
            std::mbstate_t state{};
            for (size_t i = 0; i < text.size();) {
                const size_t length = string_utils::character_length(text.substr(i), state);
                const auto ch = text.substr(i, length);
                if (std::find(ifs_characters_.begin(), ifs_characters_.end(), ch) !=
                    ifs_characters_.end()) {
                    split(i, length);
                }
                i += length;
            }
        }
        append(text.substr(begin));
    }

    void mark_started() {
        started_ = true;
    }

    void process_substitution(ProcessSubstitution substitution) {
        substitution.byte_offset = field_.text.size();
        quoted(substitution.spelling);
        field_.substitutions.push_back(std::move(substitution));
    }

    // The field has a pattern that the wildcard matcher reads, such as @(a|b).
    void mark_glob() {
        field_.glob = true;
    }

    // End the field, as between the parameters of $@.
    void field_break() {
        if (started_) {
            finish();
        }
        pending_ = false;
    }

    std::vector<Field> done() {
        if (started_) {
            finish();
        }
        return std::move(fields_);
    }

   private:
    void delimiter(std::string_view ch) {
        if (ch == " " || ch == "\t" || ch == "\n") {
            if (started_) {
                finish();
                pending_ = true;
            }
        } else {
            if (started_ || !pending_) {
                finish();
            }
            // In Zsh a trailing non-whitespace IFS character starts an empty field.
            started_ = config::is_zsh_mode();
            pending_ = false;
        }
    }

    void finish() {
        fields_.push_back(std::move(field_));
        field_ = {};
        started_ = false;
    }

    std::array<bool, 256> ifs_bytes_{};
    std::vector<std::string_view> ifs_characters_;
    std::vector<Field> fields_;
    Field field_;
    bool started_ = false;  // the field exists, also when it is empty
    bool pending_ = false;  // IFS whitespace ended the last field
};

// True for a parameter that the field expansion reads by name.
bool is_field_parameter(std::string_view name) {
    return is_plain_parameter(name) || name == "@";
}

bool literal_brace_word(const syntax::Word& word, std::string_view source) {
    if (config::is_posix_mode() || word.parts.empty()) {
        return false;
    }
    const auto text = source.substr(word.span.begin, word.span.end - word.span.begin);
    if (text.empty() || text.find('~') != std::string_view::npos ||
        text.find(kQuoteMarker) != std::string_view::npos) {
        return false;
    }
    bool has_brace = false;
    for (const auto& part : word.parts) {
        if (!part.generated_text().empty()) {
            return false;
        }
        const auto part_text = source.substr(part.span.begin, part.span.end - part.span.begin);
        if (part.kind == syntax::WordPartKind::Literal) {
            has_brace = has_brace || part_text.find('{') != std::string_view::npos;
        } else if (part.kind == syntax::WordPartKind::Escape && part_text.size() == 2 &&
                   (part_text[1] == '{' || part_text[1] == '}')) {
            has_brace = true;
        } else {
            return false;
        }
    }
    return has_brace;
}

// Only unquoted literal parts supply brace delimiters. Each choice retains its parsed expansions.
struct BraceChoices {
    size_t open;
    size_t close;
    std::vector<size_t> commas;
};

struct BraceRange {
    size_t open;
    size_t close;
    std::vector<std::string> values;
};

std::optional<BraceChoices> mixed_brace_choices(const syntax::Word& word, std::string_view source) {
    if (config::is_posix_mode() || word.parts.empty() ||
        !shell->get_shell_option(ShellOption::BraceExpand) || literal_brace_word(word, source)) {
        return std::nullopt;
    }
    std::vector<BraceChoices> stack;
    std::optional<BraceChoices> selected;
    for (const auto& part : word.parts) {
        if (part.kind != syntax::WordPartKind::Literal || !part.generated_text().empty()) {
            continue;
        }
        for (size_t i = part.span.begin; i < part.span.end; ++i) {
            if (source[i] == '{') {
                stack.push_back(BraceChoices{i, 0, {}});
            } else if (!stack.empty()) {
                if (source[i] == ',') {
                    stack.back().commas.push_back(i);
                } else if (source[i] == '}') {
                    BraceChoices finished = std::move(stack.back());
                    stack.pop_back();
                    if (!finished.commas.empty() && (!selected || finished.open < selected->open)) {
                        finished.close = i;
                        selected = std::move(finished);
                    }
                    if (stack.empty() && selected) {
                        return selected;
                    }
                }
            }
        }
    }
    return selected;
}

std::optional<BraceRange> mixed_brace_range(const syntax::Word& word, std::string_view source) {
    if (config::is_posix_mode() || word.parts.empty() ||
        !shell->get_shell_option(ShellOption::BraceExpand) || literal_brace_word(word, source)) {
        return std::nullopt;
    }
    ExpansionEngine engine(shell.get());
    std::vector<size_t> opens;
    for (const auto& part : word.parts) {
        if (part.kind != syntax::WordPartKind::Literal || !part.generated_text().empty()) {
            continue;
        }
        for (size_t i = part.span.begin; i < part.span.end; ++i) {
            if (source[i] == '{') {
                opens.push_back(i);
                continue;
            }
            if (source[i] != '}' || opens.empty()) {
                continue;
            }
            const size_t open = opens.back();
            opens.pop_back();
            const std::string_view text = source.substr(open, i - open + 1);
            if (open < part.span.begin || text.find("..") == std::string_view::npos ||
                text.find(',') != std::string_view::npos) {
                continue;
            }
            const auto values = engine.expand_braces(std::string(text));
            if (values.size() > 1 || (values.size() == 1 && values.front() != text)) {
                return BraceRange{open, i, values};
            }
        }
    }
    return std::nullopt;
}

bool mixed_brace_within_limits(const syntax::Word& word, std::string_view source) {
    struct ChildGroup {
        size_t count = 1;
        bool is_range = false;
    };
    struct Frame {
        size_t open = 0;
        size_t part_index = 0;
        size_t comma_count = 0;
        size_t max_child_depth = 0;
        size_t branch_sum = 0;
        size_t current_branch_prod = 1;
        std::vector<ChildGroup> branch_groups;
    };
    const auto check_branch_ranges = [](const std::vector<ChildGroup>& groups) {
        size_t suffix_count = 1;
        for (size_t idx = groups.size(); idx > 0; --idx) {
            const auto& group = groups[idx - 1];
            if (group.is_range &&
                group.count > ExpansionEngine::MAX_EXPANSION_SIZE / suffix_count) {
                return false;
            }
            suffix_count *= group.count;
        }
        return true;
    };

    std::vector<Frame> frames;
    frames.push_back({});

    for (size_t part_index = 0; part_index < word.parts.size(); ++part_index) {
        const auto& part = word.parts[part_index];
        if (part.kind != syntax::WordPartKind::Literal || !part.generated_text().empty()) {
            continue;
        }
        for (size_t i = part.span.begin; i < part.span.end; ++i) {
            const char ch = source[i];
            if (ch == '{') {
                frames.push_back({i, part_index, 0, 0, 0, 1, {}});
            } else if (ch == ',' && frames.size() > 1) {
                auto& top = frames.back();
                if (!check_branch_ranges(top.branch_groups)) {
                    return false;
                }
                ++top.comma_count;
                if (top.branch_sum >
                    ExpansionEngine::MAX_BRACE_PRODUCT_SIZE - top.current_branch_prod) {
                    return false;
                }
                top.branch_sum += top.current_branch_prod;
                top.current_branch_prod = 1;
                top.branch_groups.clear();
            } else if (ch == '}' && frames.size() > 1) {
                Frame finished = std::move(frames.back());
                frames.pop_back();
                Frame& parent = frames.back();

                if (finished.comma_count > 0) {
                    if (!check_branch_ranges(finished.branch_groups)) {
                        return false;
                    }
                    if (finished.branch_sum >
                        ExpansionEngine::MAX_BRACE_PRODUCT_SIZE - finished.current_branch_prod) {
                        return false;
                    }
                    const size_t group_count = finished.branch_sum + finished.current_branch_prod;
                    if (finished.comma_count + 1 > ExpansionEngine::MAX_EXPANSION_SIZE ||
                        group_count > ExpansionEngine::MAX_EXPANSION_SIZE) {
                        return false;
                    }
                    const size_t depth = finished.max_child_depth + 1;
                    if (depth > ExpansionEngine::MAX_BRACE_NESTING_DEPTH) {
                        return false;
                    }
                    parent.max_child_depth = std::max(parent.max_child_depth, depth);
                    if (group_count >
                        ExpansionEngine::MAX_BRACE_PRODUCT_SIZE / parent.current_branch_prod) {
                        return false;
                    }
                    parent.current_branch_prod *= group_count;
                    parent.branch_groups.push_back({group_count, false});
                    continue;
                }

                std::optional<size_t> range_count;
                if (finished.part_index == part_index && finished.open >= part.span.begin) {
                    const std::string_view inner =
                        source.substr(finished.open + 1, i - finished.open - 1);
                    if (inner.find("..") != std::string_view::npos &&
                        inner.find(',') == std::string_view::npos) {
                        range_count = ExpansionEngine::brace_range_size(inner);
                    }
                }
                if (range_count) {
                    if (*range_count > ExpansionEngine::MAX_EXPANSION_SIZE) {
                        return false;
                    }
                    const size_t depth = 1;
                    parent.max_child_depth = std::max(parent.max_child_depth, depth);
                    if (*range_count >
                        ExpansionEngine::MAX_BRACE_PRODUCT_SIZE / parent.current_branch_prod) {
                        return false;
                    }
                    parent.current_branch_prod *= *range_count;
                    parent.branch_groups.push_back({*range_count, true});
                } else {
                    parent.max_child_depth =
                        std::max(parent.max_child_depth, finished.max_child_depth);
                    if (finished.current_branch_prod >
                        ExpansionEngine::MAX_BRACE_PRODUCT_SIZE / parent.current_branch_prod) {
                        return false;
                    }
                    parent.current_branch_prod *= finished.current_branch_prod;
                    parent.branch_groups.insert(parent.branch_groups.end(),
                                                finished.branch_groups.begin(),
                                                finished.branch_groups.end());
                }
            }
        }
    }

    while (frames.size() > 1) {
        Frame unclosed = std::move(frames.back());
        frames.pop_back();
        Frame& parent = frames.back();
        if (!check_branch_ranges(unclosed.branch_groups)) {
            return false;
        }
        parent.max_child_depth = std::max(parent.max_child_depth, unclosed.max_child_depth);
        if (unclosed.current_branch_prod >
            ExpansionEngine::MAX_BRACE_PRODUCT_SIZE / parent.current_branch_prod) {
            return false;
        }
        parent.current_branch_prod *= unclosed.current_branch_prod;
        parent.branch_groups.insert(parent.branch_groups.end(), unclosed.branch_groups.begin(),
                                    unclosed.branch_groups.end());
    }

    return check_branch_ranges(frames.front().branch_groups);
}

// In Bash, a word such as PREFIX=~/x expands a tilde prefix after the = and after each colon.
// Return the word with each home directory as quoted text, or nothing without a prefix.
std::optional<syntax::Word> expand_assignment_word_tildes(const syntax::Word& word,
                                                          std::string_view source) {
    if (!config::is_bash_mode() || word.parts.empty() ||
        word.parts.front().kind != syntax::WordPartKind::Literal ||
        source.substr(word.span.begin, word.span.end - word.span.begin).find('~') ==
            std::string_view::npos) {
        return std::nullopt;
    }
    // Brace expansion comes first, and its results are not assignments.
    const size_t prefix = literal_brace_word(word, source) ? 0 : operand_prefix(word, source);
    if (prefix == 0) {
        return std::nullopt;
    }
    const size_t value_begin = word.span.begin + prefix;
    std::optional<syntax::Word> result;
    for (const auto& part : word.parts) {
        size_t begin = part.span.begin;
        if (part.kind == syntax::WordPartKind::Literal && part.generated_text().empty()) {
            for (size_t i = std::max(begin, value_begin); i < part.span.end; ++i) {
                if (source[i] != '~' || (i != value_begin && source[i - 1] != ':')) {
                    continue;
                }
                const size_t stop = std::min(source.find_first_of("/:", i), part.span.end);
                if (stop == part.span.end && stop != word.span.end) {
                    continue;
                }
                const auto home = tilde_home(source.substr(i, stop - i));
                if (!home) {
                    continue;
                }
                if (!result) {
                    result.emplace();
                    result->span = word.span;
                    append_word_range(*result, word, word.span.begin, part.span.begin);
                }
                if (begin < i) {
                    result->parts.push_back(part);
                    result->parts.back().span = {begin, i};
                }
                syntax::WordPart quoted_home;
                quoted_home.kind = syntax::WordPartKind::SingleQuoted;
                quoted_home.span = {i, stop};
                quoted_home.payload = '\'' + *home + '\'';
                result->parts.push_back(std::move(quoted_home));
                begin = stop;
                i = stop - 1;
            }
        }
        if (result && begin < part.span.end) {
            result->parts.push_back(part);
            result->parts.back().span.begin = begin;
        }
    }
    return result;
}

bool command_wrapper(std::string_view name) {
    return name == "command" || name == "builtin" || name == "exec";
}

bool declaration_utility(std::string_view name) {
    return name == "export" || name == "local" || name == "declare" || name == "typeset" ||
           name == "readonly" || (config::is_zsh_mode() && (name == "integer" || name == "float"));
}

bool is_text_assignment_utility(std::string_view name) {
    return name == "eval" || name == "let" || name == "alias";
}

// Return the length of an unquoted scalar assignment prefix.
size_t assignment_prefix(const syntax::Word& word, std::string_view source) {
    if (word.parts.empty() || word.parts.front().kind != syntax::WordPartKind::Literal) {
        return 0;
    }
    const auto first = word.parts.front().span;
    const auto literal = source.substr(first.begin, first.end - first.begin);
    const size_t equals = literal.find('=');
    if (equals == std::string_view::npos || !is_valid_identifier(literal.substr(0, equals))) {
        return 0;
    }
    return equals + 1;
}

// Return the length of the prefix of a native declaration operand: a name, an
// optional [subscript], an optional +, and =. bash assigns such an operand without
// field splitting. POSIX mode reads only name=.
size_t operand_prefix(const syntax::Word& word, std::string_view source) {
    if (config::is_posix_mode()) {
        return assignment_prefix(word, source);
    }
    const auto text = source.substr(word.span.begin, word.span.end - word.span.begin);
    size_t i = 0;
    while (i < text.size() &&
           (std::isalnum(static_cast<unsigned char>(text[i])) != 0 || text[i] == '_')) {
        ++i;
    }
    if (i == 0 || std::isdigit(static_cast<unsigned char>(text[0])) != 0) {
        return 0;
    }
    if (i < text.size() && text[i] == '[') {
        int depth = 0;
        char quote = '\0';
        for (; i < text.size(); ++i) {
            const char ch = text[i];
            if (ch == '\\' && quote != '\'' && i + 1 < text.size()) {
                ++i;
                continue;
            }
            if (quote != '\0') {
                if (ch == quote) {
                    quote = '\0';
                }
                continue;
            }
            if (ch == '\'' || ch == '"') {
                quote = ch;
                continue;
            }
            if (ch == '[') {
                ++depth;
            } else if (ch == ']' && --depth == 0) {
                break;
            }
        }
        if (i++ == text.size()) {
            return 0;
        }
    }
    if (i < text.size() && text[i] == '+') {
        ++i;
    }
    return i < text.size() && text[i] == '=' ? i + 1 : 0;
}

// The ( words ) of a declaration operand such as name=(a b), or null.
const syntax::WordPart* array_operand(const syntax::Word& word, size_t prefix) {
    if (word.parts.size() != 2 || word.parts.front().kind != syntax::WordPartKind::Literal ||
        word.parts.front().span.end != word.span.begin + prefix ||
        word.parts.back().kind != syntax::WordPartKind::ArrayLiteral) {
        return nullptr;
    }
    return &word.parts.back();
}

// True for a declaration operand such as $0 or $1=value. The declaration gets the
// text, and reports that a special parameter is readonly.
bool special_parameter_operand(const syntax::Word& word, std::string_view source) {
    const auto& first = word.parts.front();
    if (first.kind != syntax::WordPartKind::Parameter || first.span.end - first.span.begin != 2 ||
        std::string_view("0123456789?$#*@!").find(source[first.span.begin + 1]) ==
            std::string_view::npos) {
        return false;
    }
    return word.parts.size() == 1 || (word.parts[1].kind == syntax::WordPartKind::Literal &&
                                      source[word.parts[1].span.begin] == '=');
}

}  // namespace

std::vector<std::string> ShellScriptInterpreter::expand_word_list(std::string text) {
    std::string ifs_storage;
    const std::string ifs(cjsh_env::get_ifs_delimiters_view(ifs_storage));
    std::vector<syntax::Word> words;
    for (bool closed = false; !closed;) {
        try {
            syntax::Parser reader(text,
                                  syntax::with_runtime_extensions(syntax::current_grammar_rules()));
            words = reader.word_list(ifs);
            closed = true;
        } catch (const syntax::SyntaxError& error) {
            const std::string_view message = error.what();
            if (message == "unterminated single quote") {
                text.push_back('\'');
            } else if (message == "unterminated double quote") {
                text.push_back('"');
            } else {
                throw;
            }
        }
    }
    std::vector<std::string> out;
    for (const auto& word : words) {
        expand_word_fields(word, text, out, nullptr, Pathnames::Off);
    }
    return out;
}

void ShellScriptInterpreter::expand_command_word(const syntax::Word& word, std::string_view source,
                                                 std::vector<std::string>& out,
                                                 std::vector<ProcessSubstitution>* substitutions) {
    // This function runs for each word of each command, so it must stay small.
    if (config::is_bash_mode()) {
        expand_bash_command_word(word, source, out, substitutions);
    } else {
        expand_word_fields(word, source, out, substitutions);
    }
}

void ShellScriptInterpreter::expand_bash_command_word(
    const syntax::Word& word, std::string_view source, std::vector<std::string>& out,
    std::vector<ProcessSubstitution>* substitutions) {
    const auto with_homes = expand_assignment_word_tildes(word, source);
    expand_word_fields(with_homes ? *with_homes : word, source, out, substitutions);
}

namespace {

// Append the text of a word that is one plain literal. Return false for each other word.
// This word is the most frequent one, so it gets a function with a small stack frame.
bool append_plain_literal(const syntax::Word& word, std::string_view source,
                          std::vector<std::string>& out) {
    const auto& part = word.parts.front();
    const auto text = source.substr(part.span.begin, part.span.end - part.span.begin);
    if (part.kind != syntax::WordPartKind::Literal || !part.generated_text().empty() ||
        text.empty() || text.front() == '~' || syntax::may_have_zsh_pattern(text) ||
        (text != "[" && text.find_first_of("{*?[") != std::string_view::npos)) {
        return false;
    }
    out.emplace_back(text);
    return true;
}

}  // namespace

// Expand a word of one part that needs no general expansion: a quoted text, $((expression)),
// "$name", or $name. Return false for each other word.
bool ShellScriptInterpreter::expand_single_part_word(const syntax::Word& word,
                                                     std::string_view source,
                                                     std::vector<std::string>& out,
                                                     Pathnames pathnames) {
    const auto& part = word.parts.front();
    const auto text = source.substr(part.span.begin, part.span.end - part.span.begin);
    if (part.kind == syntax::WordPartKind::SingleQuoted ||
        (part.kind == syntax::WordPartKind::DoubleQuoted && part.parts().empty() &&
         text.find('\\') == std::string_view::npos)) {
        out.emplace_back(text.substr(1, text.size() - 2));
        return true;
    }
    if (part.kind == syntax::WordPartKind::Arithmetic) {
        std::string ifs_storage;
        const std::string_view ifs = cjsh_env::get_ifs_delimiters_view(ifs_storage);
        if (ifs == " \t\n" || ifs.find_first_of("-0123456789") == std::string_view::npos) {
            std::string value;
            if (expand_value_part(part, source, false, value)) {
                out.push_back(std::move(value));
            }
            return true;
        }
    }
    if (config::is_zsh_mode()) {
        return false;
    }
    // "$name" is one field, with no splitting or pathname expansion.
    if (part.kind == syntax::WordPartKind::DoubleQuoted && part.parts().size() == 1) {
        const auto& inner = part.parts().front();
        const auto inner_text = source.substr(inner.span.begin, inner.span.end - inner.span.begin);
        if (inner.kind == syntax::WordPartKind::Parameter && inner.parts().empty() &&
            inner.span.begin == part.span.begin + 1 && inner.span.end + 1 == part.span.end &&
            inner_text.size() > 1 && inner_text.front() == '$' &&
            inner_text.find('\\') == std::string_view::npos &&
            parameter_open_brace(inner_text) == std::string_view::npos) {
            const std::string_view name = inner_text.substr(1);
            if (name == "@") {
                const auto& params = flags::get_positional_parameters();
                out.insert(out.end(), params.begin(), params.end());
                return true;
            }
            if (name.size() == 1 && name.front() >= '1' && name.front() <= '9') {
                check_parameter_set(name);
                out.push_back(flags::get_positional_parameter(name.front() - '1'));
                return true;
            }
            if (is_valid_identifier(name) && !is_dynamic_parameter(name)) {
                const std::string var_name(name);
                const auto lookup = variable_manager.find_plain_scalar_ptr(var_name);
                if (lookup.resolved) {
                    if (lookup.value == nullptr) {
                        if (shell->get_shell_option(ShellOption::Nounset)) {
                            throw InterpreterError(
                                "parameter expansion error: " + var_name + ": parameter not set",
                                InterpreterError::Kind::Nounset);
                        }
                        out.emplace_back();
                        return true;
                    }
                    out.push_back(*lookup.value);
                    return true;
                }
                if (!nameref_array_fields(variable_manager, name)) {
                    check_parameter_set(name);
                    out.push_back(expand_parameter_expression(var_name));
                    return true;
                }
            }
        }
    }
    // An unquoted $name gives no field when empty, and splits directly when
    // pathname expansion cannot change its value.
    if (part.kind == syntax::WordPartKind::Parameter && part.parts().empty() && text.size() > 1 &&
        text.front() == '$' && text.find('\\') == std::string_view::npos &&
        parameter_open_brace(text) == std::string_view::npos) {
        const std::string_view name = text.substr(1);
        if (is_valid_identifier(name) && !is_dynamic_parameter(name) &&
            !nameref_array_fields(variable_manager, name)) {
            static constexpr auto kExpandFlags = [] {
                std::array<std::uint8_t, 256> flags{};
                flags[static_cast<unsigned char>('*')] = 1U;
                flags[static_cast<unsigned char>('?')] = 1U;
                flags[static_cast<unsigned char>('[')] = 1U;
                flags[static_cast<unsigned char>('\\')] = 1U;
                flags[static_cast<unsigned char>('(')] = 2U;
                flags[static_cast<unsigned char>(' ')] = 4U;
                flags[static_cast<unsigned char>('\t')] = 4U;
                flags[static_cast<unsigned char>('\n')] = 4U;
                return flags;
            }();
            const std::string var_name(name);
            std::string value_storage;
            std::string_view value_view;
            const auto lookup = variable_manager.find_plain_scalar_ptr(var_name);
            if (lookup.resolved) {
                if (lookup.value == nullptr) {
                    if (shell->get_shell_option(ShellOption::Nounset)) {
                        throw InterpreterError(
                            "parameter expansion error: " + var_name + ": parameter not set",
                            InterpreterError::Kind::Nounset);
                    }
                    return true;
                }
                value_view = *lookup.value;
            } else {
                check_parameter_set(name);
                value_storage = expand_parameter_expression(var_name);
                value_view = value_storage;
            }
            if (value_view.empty()) {
                return true;
            }

            std::string ifs_storage;
            const std::string_view ifs = cjsh_env::get_ifs_delimiters_view(ifs_storage);
            const std::uint8_t glob_mask =
                pathnames != Pathnames::Off && !shell->get_shell_option(ShellOption::Noglob)
                    ? static_cast<std::uint8_t>(1U | (config::extglob_enabled ? 2U : 0U))
                    : 0U;
            if (ifs == " \t\n") {
                const char* const data = value_view.data();
                const size_t len = value_view.size();
                std::uint8_t seen = 0;
                for (size_t idx = 0; idx < len; ++idx) {
                    seen |= kExpandFlags[static_cast<unsigned char>(data[idx])];
                }
                if ((seen & glob_mask) == 0) {
                    if ((seen & 4U) == 0) {
                        if (!value_storage.empty() && value_view.data() == value_storage.data()) {
                            out.push_back(std::move(value_storage));
                        } else {
                            out.emplace_back(value_view);
                        }
                        return true;
                    }
                    if (len >= 32) {
                        out.reserve(out.size() + len / 4);
                    }
                    size_t pos = 0;
                    while (pos < len) {
                        while (pos < len &&
                               (kExpandFlags[static_cast<unsigned char>(data[pos])] & 4U) != 0) {
                            ++pos;
                        }
                        if (pos >= len) {
                            break;
                        }
                        const size_t start = pos;
                        while (pos < len &&
                               (kExpandFlags[static_cast<unsigned char>(data[pos])] & 4U) == 0) {
                            ++pos;
                        }
                        out.emplace_back(data + start, pos - start);
                    }
                    return true;
                }
            } else {
                const bool no_glob =
                    glob_mask == 0 ||
                    (value_view.find_first_of("*?[\\") == std::string_view::npos &&
                     (!config::extglob_enabled || value_view.find('(') == std::string_view::npos));
                if (no_glob &&
                    (ifs.empty() || value_view.find_first_of(ifs) == std::string_view::npos)) {
                    if (!value_storage.empty() && value_view.data() == value_storage.data()) {
                        out.push_back(std::move(value_storage));
                    } else {
                        out.emplace_back(value_view);
                    }
                    return true;
                }
            }
        }
    }
    return false;
}

void ShellScriptInterpreter::expand_word_fields(const syntax::Word& word, std::string_view source,
                                                std::vector<std::string>& out,
                                                std::vector<ProcessSubstitution>* substitutions,
                                                Pathnames pathnames) {
    // The fast paths stay out of expand_complex_word, because its stack frame is large.
    bool zsh_split_parameter = false;
    const auto has_zsh_split_parameter = [&](const auto& self,
                                             const syntax::WordPart& part) -> bool {
        if (part.kind == syntax::WordPartKind::Parameter) {
            const auto text = source.substr(part.span.begin, part.span.end - part.span.begin);
            const auto joined = joined_parameter_source(text);
            const auto logical_text = joined ? std::string_view(joined->text) : text;
            if (syntax::zsh_split_prefix(parameter_name(logical_text))) {
                return true;
            }
            std::optional<IndirectParameter> indirect;
            if (const auto array = parameter_array(part, source, logical_text, indirect)) {
                if (array->split_enabled) {
                    return true;
                }
            }
        }
        return std::any_of(part.parts().begin(), part.parts().end(),
                           [&](const syntax::WordPart& child) { return self(self, child); });
    };
    if (config::is_zsh_mode()) {
        zsh_split_parameter =
            std::any_of(word.parts.begin(), word.parts.end(), [&](const syntax::WordPart& part) {
                return has_zsh_split_parameter(has_zsh_split_parameter, part);
            });
    }
    if (!zsh_split_parameter && word.parts.size() == 1 &&
        (word.parts.front().kind == syntax::WordPartKind::Literal
             ? append_plain_literal(word, source, out)
             : expand_single_part_word(word, source, out, pathnames))) {
        return;
    }
    expand_complex_word(word, source, out, substitutions, pathnames);
}

void ShellScriptInterpreter::expand_complex_word(const syntax::Word& word, std::string_view source,
                                                 std::vector<std::string>& out,
                                                 std::vector<ProcessSubstitution>* substitutions,
                                                 Pathnames pathnames) {
    // Zsh expands substitutions once before it generates brace alternatives.
    syntax::Word current_word = word;
    const bool late_braces = config::is_zsh_mode() && !word_has_process_substitution(current_word);
    if (!late_braces && mixed_brace_within_limits(current_word, source)) {
        for (;;) {
            const auto choices = mixed_brace_choices(current_word, source);
            const auto range = mixed_brace_range(current_word, source);
            if (range && (!choices || range->open < choices->open)) {
                if (range->values.size() == 1) {
                    syntax::Word selected;
                    append_word_range(selected, current_word, current_word.span.begin, range->open);
                    syntax::WordPart generated;
                    generated.kind = syntax::WordPartKind::Literal;
                    generated.span = {range->open, range->close + 1};
                    generated.payload = range->values.front();
                    selected.parts.push_back(std::move(generated));
                    append_word_range(selected, current_word, range->close + 1,
                                      current_word.span.end);
                    selected.span =
                        selected.parts.empty()
                            ? syntax::Span{current_word.span.begin, current_word.span.begin}
                            : syntax::Span{selected.parts.front().span.begin,
                                           selected.parts.back().span.end};
                    current_word = std::move(selected);
                    continue;
                }
                for (const auto& value : range->values) {
                    syntax::Word selected;
                    append_word_range(selected, current_word, current_word.span.begin, range->open);
                    syntax::WordPart generated;
                    generated.kind = syntax::WordPartKind::Literal;
                    generated.span = {range->open, range->close + 1};
                    generated.payload = value;
                    selected.parts.push_back(std::move(generated));
                    append_word_range(selected, current_word, range->close + 1,
                                      current_word.span.end);
                    selected.span =
                        selected.parts.empty()
                            ? syntax::Span{current_word.span.begin, current_word.span.begin}
                            : syntax::Span{selected.parts.front().span.begin,
                                           selected.parts.back().span.end};
                    expand_word_fields(selected, source, out, substitutions, pathnames);
                }
                return;
            }
            if (choices) {
                size_t start = choices->open + 1;
                auto commas = choices->commas;
                commas.push_back(choices->close);
                for (const size_t end : commas) {
                    syntax::Word selected;
                    append_word_range(selected, current_word, current_word.span.begin,
                                      choices->open);
                    append_word_range(selected, current_word, start, end);
                    append_word_range(selected, current_word, choices->close + 1,
                                      current_word.span.end);
                    selected.span =
                        selected.parts.empty()
                            ? syntax::Span{current_word.span.begin, current_word.span.begin}
                            : syntax::Span{selected.parts.front().span.begin,
                                           selected.parts.back().span.end};
                    expand_word_fields(selected, source, out, substitutions, pathnames);
                    start = end + 1;
                }
                return;
            }
            break;
        }
    }
    const syntax::Word& expanded_word = current_word;
    std::string ifs_storage;
    const std::string_view ifs = cjsh_env::get_ifs_delimiters_view(ifs_storage);
    if (expanded_word.parts.size() == 1 &&
        expanded_word.parts.front().kind == syntax::WordPartKind::Arithmetic &&
        ifs.find_first_of("-0123456789") == std::string_view::npos) {
        std::string value;
        if (expand_value_part(expanded_word.parts.front(), source, false, value)) {
            out.push_back(std::move(value));
        }
        return;
    }
    FieldBuilder fields(ifs);
    const auto joined = [&](const std::vector<std::string>& values) {
        const auto separator = string_utils::first_character(ifs);
        std::string out;
        for (size_t i = 0; i < values.size(); ++i) {
            if (i > 0) {
                out += separator;
            }
            out += values[i];
        }
        return out;
    };

    std::function<void(const syntax::WordPart&, bool)> expand_part;
    expand_part = [&](const syntax::WordPart& part, bool quoted) {
        const std::string_view text =
            !part.generated_text().empty()
                ? part.generated_text()
                : source.substr(part.span.begin, part.span.end - part.span.begin);
        switch (part.kind) {
            case syntax::WordPartKind::ArrayLiteral:
                // Outside a Zsh declaration, name=(...) is a filename with glob qualifiers.
                if (config::is_zsh_mode()) {
                    if (!syntax::is_zsh_glob_qualifier(text) &&
                        !shell->get_shell_option(ShellOption::Noglob)) {
                        throw InterpreterError("invalid glob qualifier: " + std::string(text),
                                               InterpreterError::Kind::GlobNoMatch);
                    }
                    fields.literal(text);
                    fields.mark_glob();
                }
                break;
            case syntax::WordPartKind::Literal:
                if (quoted) {
                    fields.quoted(text);
                } else {
                    fields.literal(text);
                    if (config::is_zsh_mode() && (syntax::has_zsh_ksh_glob_operator(text) ||
                                                  syntax::has_zsh_unclosed_glob_bracket(text))) {
                        fields.mark_glob();
                    }
                }
                break;
            case syntax::WordPartKind::ExtendedGlob:
                if (!quoted && config::is_zsh_mode() && text.find('|') != std::string_view::npos) {
                    fields.mark_glob();
                }
                if (quoted || part.parts().empty()) {
                    if (quoted) {
                        fields.quoted(text);
                    } else {
                        fields.literal(text);
                    }
                } else {
                    fields.literal(text.substr(0, 1));
                    size_t cursor = part.span.begin + 1;
                    for (const auto& inner : part.parts()) {
                        if (inner.span.begin > cursor) {
                            fields.literal(source.substr(cursor, inner.span.begin - cursor));
                        }
                        expand_part(inner, false);
                        cursor = inner.span.end;
                    }
                    const size_t end = part.span.end - 1;
                    if (cursor < end) {
                        fields.literal(source.substr(cursor, end - cursor));
                    }
                    fields.literal(text.substr(text.size() - 1));
                }
                if (!quoted) {
                    fields.mark_glob();
                }
                break;
            case syntax::WordPartKind::Escape:
                if (const auto value = escape_value(text); !value.empty()) {
                    fields.quoted(value, false);
                }
                break;
            case syntax::WordPartKind::SingleQuoted:
                fields.quoted(text.substr(1, text.size() - 2));
                break;
            case syntax::WordPartKind::DollarSingleQuoted: {
                std::string value;
                (void)expand_value_part(part, source, false, value);
                fields.quoted(value);
                break;
            }
            case syntax::WordPartKind::DoubleQuoted: {
                const auto& children = part.parts();
                const bool only_param = children.size() == 1 &&
                                        children.front().kind == syntax::WordPartKind::Parameter &&
                                        children.front().span.begin == part.span.begin + 1 &&
                                        children.front().span.end + 1 == part.span.end;
                // "$@" alone gives no field without positional parameters.
                if (!only_param) {
                    fields.mark_started();
                }
                size_t pos = part.span.begin + 1;
                const size_t end = part.span.end - 1;
                size_t next_part = 0;
                std::string pending_text;
                const auto flush = [&] {
                    if (!pending_text.empty()) {
                        fields.quoted(pending_text);
                        pending_text.clear();
                    }
                };
                while (pos < end) {
                    if (next_part < children.size() && children[next_part].span.begin == pos) {
                        flush();
                        expand_part(children[next_part], true);
                        pos = children[next_part++].span.end;
                        continue;
                    }
                    const char ch = source[pos];
                    if (ch == '\\' && pos + 1 < end &&
                        std::string_view("$`\"\\\n").find(source[pos + 1]) !=
                            std::string_view::npos) {
                        if (source[pos + 1] != '\n') {
                            pending_text += source[pos + 1];
                        }
                        pos += 2;
                        continue;
                    }
                    pending_text += ch;
                    ++pos;
                }
                flush();
                break;
            }
            case syntax::WordPartKind::Parameter: {
                const auto continued_parameter = joined_parameter_source(text);
                const std::string_view logical_text =
                    continued_parameter ? std::string_view(continued_parameter->text) : text;
                const std::string_view name = parameter_name(logical_text);
                const auto split_prefix =
                    config::is_zsh_mode() ? syntax::zsh_split_prefix(name) : 0;
                const bool split_fields =
                    split_prefix ? split_prefix == 1
                                 : !config::is_zsh_mode() ||
                                       shell->get_shell_option(ShellOption::ShWordSplit);
                bool emitted = false;
                const auto emit = [&](const syntax::Word& operand,
                                      const std::optional<std::string>& home) {
                    emitted = true;
                    if (home) {
                        fields.quoted(*home);
                    }
                    for (const auto& inner : operand.parts) {
                        if ((!quoted || split_prefix == 1) &&
                            inner.kind == syntax::WordPartKind::Literal) {
                            const auto literal =
                                source.substr(inner.span.begin, inner.span.end - inner.span.begin);
                            if (config::extglob_enabled &&
                                literal.find('(') != std::string_view::npos) {
                                fields.mark_glob();
                            }
                            fields.expansion(literal, split_fields);
                        } else {
                            expand_part(inner, quoted);
                        }
                    }
                };
                if (split_prefix) {
                    const auto value = expand_tree_parameter(part, source, quoted, emit);
                    if (!emitted) {
                        if (split_fields) {
                            fields.expansion(value, true);
                        } else {
                            fields.quoted(value);
                        }
                    }
                    break;
                }
                std::optional<IndirectParameter> indirect;
                auto array = parameter_array(part, source, logical_text, indirect);
                if (!array) {
                    array = posix_positional_test_fields(logical_text);
                }
                const IndirectParameter* parameter = indirect ? &*indirect : nullptr;
                if (quoted && (!array || array->star)) {
                    fields.mark_started();
                }
                if (array) {
                    auto values = is_array_slice(array->operation)
                                      ? std::vector<std::string>{}
                                      : array_values(variable_manager, *array);
                    if (const auto operand = apply_array_operation(part, source, quoted, *array,
                                                                   parameter, values)) {
                        if (quoted && operand->begin == operand->end) {
                            fields.mark_started();
                        }
                        (void)expand_parameter_operand(part, source, quoted, *operand, emit);
                        break;
                    }
                    if (quoted && array->star) {
                        fields.quoted(joined(values));
                        break;
                    }
                    if (config::is_zsh_mode() && quoted && !array->star && array->name != "@" &&
                        values.empty() && !variable_manager.is_indexed_array(array->name) &&
                        !variable_manager.is_associative_array(array->name) &&
                        !variable_manager.variable_is_set(array->name)) {
                        fields.quoted("");
                        break;
                    }
                    // Unquoted, bash 5.3 joins the parameters with the first IFS
                    // character and splits the result. So an empty parameter is a field
                    // when IFS has no whitespace.
                    const bool positional = array->name == "@" || array->name == "*";

                    if (!quoted && split_fields && !ifs.empty()) {
                        fields.expansion(joined(values));
                        break;
                    }
                    for (size_t i = 0; i < values.size(); ++i) {
                        if (i > 0) {
                            fields.field_break();
                        }
                        if (quoted) {
                            fields.quoted(values[i]);
                        } else {
                            fields.expansion(values[i], split_fields);
                        }
                    }
                    break;
                }
                if ((parameter_open_brace(logical_text) != std::string_view::npos ||
                     config::is_zsh_mode()) &&
                    (!is_field_parameter(name) || !part.parts().empty())) {
                    const std::string result =
                        expand_tree_parameter(part, source, quoted, emit, nullptr, parameter);
                    if (!emitted) {
                        if (quoted) {
                            fields.quoted(result);
                        } else {
                            fields.expansion(result, split_fields);
                        }
                    }
                    break;
                }
                if (!is_field_parameter(name)) {
                    const std::string value = expand_parameter_expression(std::string(name));
                    if (quoted) {
                        fields.quoted(value);
                    } else {
                        fields.expansion(value, split_fields);
                    }
                    break;
                }
                check_parameter_set(name);
                std::string value;
                if (scalar_special_parameter(name)) {
                    value = parameter_utils::get_special_parameter_value(std::string(name),
                                                                         shell.get());
                } else if (is_dynamic_parameter(name)) {
                    value = cjsh_env::get_shell_variable_value(std::string(name));
                } else {
                    value = expand_parameter_expression(std::string(name));
                }
                if (quoted) {
                    fields.quoted(value);
                } else {
                    fields.expansion(value, split_fields);
                }
                break;
            }
            case syntax::WordPartKind::ProcessSubstitution:
                // The pipeline replaces this text with the path of its pipe.
                fields.process_substitution(prepare_process_substitution(part, source));
                break;
            case syntax::WordPartKind::Arithmetic:
            case syntax::WordPartKind::CommandSubstitution:
            case syntax::WordPartKind::Backquote: {
                std::string value;
                (void)expand_value_part(part, source, quoted, value);
                if (quoted) {
                    fields.quoted(value);
                } else {
                    fields.expansion(value);
                }
                break;
            }
            default:
                break;
        }
    };

    const auto tilde = tilde_prefix(expanded_word, source);
    ExpansionEngine engine(shell.get());
    const bool brace_word = !late_braces && literal_brace_word(expanded_word, source);
    for (size_t i = 0; i < expanded_word.parts.size(); ++i) {
        const syntax::WordPart& part = expanded_word.parts[i];
        if (brace_word && i == 0) {
            std::string text;
            for (const auto& brace_part : expanded_word.parts) {
                const std::string_view part_text = source.substr(
                    brace_part.span.begin, brace_part.span.end - brace_part.span.begin);
                if (brace_part.kind == syntax::WordPartKind::Escape) {
                    text += '\x1F';
                    text += part_text.back();
                } else {
                    text += part_text;
                }
            }
            if (!looks_like_assignment(text)) {
                for (const auto& value : engine.expand_braces(text)) {
                    std::string literal = value;
                    literal.erase(std::remove(literal.begin(), literal.end(), '\x1F'),
                                  literal.end());
                    fields.literal(literal);
                    fields.field_break();
                }
                break;
            }
        }
        if (i == 0 && tilde) {
            const auto home = tilde_home(*tilde, source);
            if (home) {
                const syntax::Word rest = word_after_tilde_prefix(expanded_word, *tilde);
                fields.quoted(*home);
                for (const auto& suffix : rest.parts) {
                    expand_part(suffix, false);
                }
                break;
            }
        }
        expand_part(part, false);
    }

    for (auto& field : fields.done()) {
        const size_t start = out.size();
        const bool glob = field.glob && pathnames != Pathnames::Off &&
                          !shell->get_shell_option(ShellOption::Noglob);
        const auto emit = [&](const std::string& pattern, std::string text) {
            if (glob) {
                auto matches = engine.expand_wildcards(pattern);
                if (pathnames != Pathnames::OneMatch || matches.size() <= 1) {
                    for (auto& match : matches) {
                        out.push_back(std::move(match));
                    }
                    return;
                }
            }
            out.push_back(std::move(text));
        };
        if (late_braces && field.braces == FieldBuilder::Braces::Expand &&
            shell->get_shell_option(ShellOption::BraceExpand)) {
            for (auto& pattern : engine.expand_braces(field.pattern)) {
                if (config::is_zsh_mode() && !pattern.empty() && pattern.front() == '~') {
                    const size_t slash = pattern.find('/');
                    if (const auto home =
                            tilde_home(pattern.substr(0, slash), slash != std::string::npos)) {
                        std::string prefix;
                        FieldBuilder::quote(prefix, *home);
                        pattern.replace(0, slash, prefix);
                    }
                }
                emit(pattern, remove_escape_markers(pattern));
            }
        } else {
            emit(field.pattern, std::move(field.text));
        }
        if (substitutions) {
            for (size_t index = start; index < out.size(); ++index) {
                for (auto item : field.substitutions) {
                    item.index = index;
                    substitutions->push_back(std::move(item));
                }
            }
        }
    }
}

void ShellScriptInterpreter::expand_arguments(const syntax::Command& command,
                                              std::string_view source, Command& prepared,
                                              ArgumentPhase phase, std::string_view prefix_trace) {
    const auto emit_assignment = [&](const syntax::Word& word, size_t prefix) {
        const size_t value_begin = word.span.begin + prefix;
        std::string value = syntax::join_word_prefix(word, source, value_begin);
        if (!config::is_posix_mode() && prefix > 1 && value.find('[') != std::string::npos) {
            const bool append = source[value_begin - 2] == '+';
            syntax::Word target;
            target.span = {word.span.begin, value_begin - 1 - append};
            append_word_range(target, word, target.span.begin, target.span.end);
            std::string reference;
            const bool associative = variable_manager.is_associative_array(
                std::string(source.substr(target.span.begin, value.find('['))));
            if (expand_assignment_target(target, source, associative, reference)) {
                value = variable_manager.quote_associative_subscript(std::move(reference));
                value += append ? "+=" : "=";
            }
        }
        (void)expand_word_value(word, source, word.span.begin + prefix, value);
        prepared.args.push_back(std::move(value));
    };
    prepared.args.reserve(command.assignments.size() + command.words.size());
    // POSIX expands the command words before the assignment words (XCU 2.9.1).
    const bool words_first =
        config::is_posix_mode() && !command.assignments.empty() && !command.words.empty();
    const auto expand_assignments = [&] {
        struct TempPrefixAssignmentGuard {
            VariableManager& manager;
            std::vector<VariableManager::TempScalarSnapshot> snapshots;
            ~TempPrefixAssignmentGuard() {
                for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it) {
                    manager.restore_temporary_scalar(*it);
                }
            }
        } prefix_guard{variable_manager, {}};

        for (size_t idx = 0; idx < command.assignments.size(); ++idx) {
            const auto& word = command.assignments[idx];
            const size_t prefix = operand_prefix(word, source);
            if (prefix > 0) {
                emit_assignment(word, prefix);
            } else {
                const auto text = source.substr(word.span.begin, word.span.end - word.span.begin);
                const size_t equals = text.find('=');
                emit_assignment(word, equals == std::string_view::npos ? 0 : equals + 1);
            }
            std::string& expanded = prepared.args.back();
            const size_t eq = expanded.find('=');
            if (!config::is_posix_mode() && !command.words.empty() && eq != std::string::npos) {
                if (const auto* array = array_operand(word, prefix)) {
                    // The command gets the words of an array literal as text, as in Bash.
                    expanded += '(';
                    const char* separator = "";
                    for (const auto& element :
                         std::get<syntax::WordPart::Elements>(array->payload)) {
                        expanded += std::exchange(separator, " ");
                        for (const auto& part : element.parts) {
                            if (part.kind == syntax::WordPartKind::Literal) {
                                expanded +=
                                    source.substr(part.span.begin, part.span.end - part.span.begin);
                            } else {
                                (void)expand_value_part(part, source, false, expanded);
                            }
                        }
                    }
                    expanded += ')';
                }
                if (eq > 1 && expanded[eq - 1] == '+' &&
                    is_valid_identifier(std::string_view(expanded).substr(0, eq - 1))) {
                    const std::string name = expanded.substr(0, eq - 1);
                    std::string target = name;
                    if (variable_manager.is_nameref(name)) {
                        const std::string resolved =
                            variable_manager.resolve_nameref_reference(name);
                        if (!resolved.empty() && is_valid_identifier(resolved)) {
                            target = resolved;
                        }
                    }
                    std::string assignment = target + "=";
                    assignment += variable_manager.appended_value(name, expanded.substr(eq + 1));
                    expanded = std::move(assignment);
                } else if (eq > 0 &&
                           is_valid_identifier(std::string_view(expanded).substr(0, eq))) {
                    const std::string name = expanded.substr(0, eq);
                    if (variable_manager.is_nameref(name)) {
                        const std::string resolved =
                            variable_manager.resolve_nameref_reference(name);
                        if (!resolved.empty() && is_valid_identifier(resolved) &&
                            resolved != name) {
                            expanded.replace(0, eq, resolved);
                        }
                    }
                }
            }
            if (idx + 1 < command.assignments.size()) {
                const size_t eq = expanded.find('=');
                if (eq != std::string::npos) {
                    const std::string name = expanded.substr(0, eq);
                    if (is_valid_identifier(name) && !readonly_manager_is_declared(name)) {
                        prefix_guard.snapshots.push_back(
                            variable_manager.bind_temporary_scalar(name, expanded.substr(eq + 1)));
                    }
                }
            }
        }
    };
    // Put the assignment words before the command words that PREPARED holds.
    const auto prepend_assignments = [&] {
        std::vector<std::string> words = std::move(prepared.args);
        prepared.args.clear();
        expand_assignments();
        prepared.assignment_word_count = prepared.args.size();
        prepared.args.insert(prepared.args.end(), std::make_move_iterator(words.begin()),
                             std::make_move_iterator(words.end()));
    };
    if (phase == ArgumentPhase::Assignments) {
        prepend_assignments();
        return;
    }
    if (!words_first && phase != ArgumentPhase::Words) {
        expand_assignments();
    }
    size_t first = prepared.args.size();
    DeclarationArrays declaration_arrays;
    // Preserve literal assignment syntax for Zsh. A quoted "x=3" is an ordinary argument.
    std::string declaration_trace;
    size_t traced_words = 0;
    const auto trace_words = [&] {
        while (traced_words < prepared.args.size()) {
            if (!declaration_trace.empty()) {
                declaration_trace.push_back(' ');
            }
            declaration_trace += cjsh_env::quote_trace_value(prepared.args[traced_words++]);
        }
    };
    bool scalar_operands = false;
    // True for alias. Its NAME=value operands expand as assignments, as in Bash.
    bool alias_operands = false;
    // False until the words give the name of the utility that runs.
    bool utility_known = false;
    // Bash and Zsh distinguish a literal declaration command from a name after expansion.
    bool literal_utility = !config::is_bash_mode() && !config::is_zsh_mode();
    bool noglob = false;
    for (const auto& word : command.words) {
        if (config::is_zsh_mode() && prepared.args.size() == first &&
            source.substr(word.span.begin, word.span.end - word.span.begin) == "noglob") {
            noglob = true;
            continue;
        }
        if (scalar_operands) {
            const size_t prefix =
                alias_operands ? assignment_prefix(word, source) : operand_prefix(word, source);
            const auto* array = prefix ? array_operand(word, prefix) : nullptr;
            if (array != nullptr && !alias_operands) {
                const auto utility =
                    std::find_if(prepared.args.begin() + static_cast<std::ptrdiff_t>(first),
                                 prepared.args.end(), declaration_utility);
                if (utility != prepared.args.end()) {
                    const auto is_operand = [](const std::string& arg) {
                        return arg.size() < 2 || (arg[0] != '-' && arg[0] != '+') || arg == "--";
                    };
                    const auto last = std::find_if(utility + 1, prepared.args.end(), is_operand);
                    std::string target(source.substr(word.span.begin, prefix));
                    if (config::is_zsh_mode()) {
                        const auto index = prepared.args.size() - first;
                        const std::string name = target.substr(0, target.size() - 1);
                        if (!is_valid_identifier(name)) {
                            throw InterpreterError(name + ": not valid in this context",
                                                   InterpreterError::Kind::ListAbort);
                        }
                        const bool associative =
                            variable_manager.is_associative_array(name) ||
                            std::any_of(utility + 1, last, [](const auto& option) {
                                return option.find('A') != std::string::npos;
                            });
                        auto elements = expand_array_assignment(*array, source, associative);
                        if (traces()) {
                            trace_words();
                            declaration_trace += " " + target;
                            append_zsh_trace_array(declaration_trace, elements);
                        }
                        declaration_arrays.emplace(index, std::move(elements));
                        prepared.args.push_back(std::move(target));
                    } else {
                        assign_declaration_array(*utility, {utility + 1, last}, target, *array,
                                                 source);
                        target.pop_back();
                        bool append = false;
                        prepared.args.push_back(normalize_assignment_target(target, append));
                    }
                    traced_words = prepared.args.size();
                    continue;
                }
            }
            if (prefix && literal_utility && array == nullptr) {
                const bool trace = !alias_operands && config::is_zsh_mode() && traces();
                if (trace) {
                    trace_words();
                }
                emit_assignment(word, prefix);
                if (trace) {
                    const std::string_view value = prepared.args.back();
                    const size_t start = value.find('=') + 1;
                    declaration_trace.push_back(' ');
                    declaration_trace.append(value.substr(0, start));
                    declaration_trace += cjsh_env::quote_trace_value(value.substr(start));
                    traced_words = prepared.args.size();
                }
                continue;
            }
            if (!alias_operands && special_parameter_operand(word, source)) {
                prepared.args.emplace_back(
                    source.substr(word.span.begin, word.span.end - word.span.begin));
                continue;
            }
        }
        const size_t operand_index = prepared.args.size();
        const bool needs_name = operand_index == first;
        if (!needs_name && !config::is_posix_mode() &&
            is_text_assignment_utility(prepared.args[first])) {
            const size_t prefix = operand_prefix(word, source);
            if (const auto* array = prefix ? array_operand(word, prefix) : nullptr) {
                // The utility reads the literal as text.
                std::string text(source.substr(word.span.begin, prefix));
                text += '(';
                for (const auto& element : std::get<syntax::WordPart::Elements>(array->payload)) {
                    (void)expand_word_value(element, source, element.span.begin, text);
                    text += ' ';
                }
                if (text.back() == ' ') {
                    text.pop_back();
                }
                prepared.args.push_back(text + ')');
                continue;
            }
        }
        try {
            if (noglob) {
                expand_word_fields(word, source, prepared.args, &prepared.process_substitutions,
                                   Pathnames::Off);
            } else {
                expand_command_word(word, source, prepared.args, &prepared.process_substitutions);
            }
        } catch (InterpreterError& error) {
            if (config::is_zsh_mode() && error.kind == InterpreterError::Kind::GlobNoMatch &&
                !needs_name) {
                // Zsh expands filenames in the child when it runs an external command.
                const auto& name = prepared.args[first];
                bool external = !has_function(name) &&
                                !shell->get_builtins()->is_builtin_or_runtime_command(name);
                if (name == "command" && !has_function(name)) {
                    external = true;
                    for (size_t i = first + 1; i < operand_index; ++i) {
                        const auto& option = prepared.args[i];
                        if (option.size() < 2 || option.front() != '-' || option == "--") {
                            break;
                        }
                        if (option.find_first_of("vV") != std::string::npos) {
                            external = false;
                            break;
                        }
                    }
                }
                if (external) {
                    error.kind = InterpreterError::Kind::Command;
                }
            }
            throw;
        }
        const auto text = source.substr(word.span.begin, word.span.end - word.span.begin);
        if (!needs_name && prepared.args[first] == "unset" &&
            text.find('[') != std::string_view::npos &&
            std::any_of(word.parts.begin(), word.parts.end(), word_part_has_expansion)) {
            for (size_t i = operand_index; i < prepared.args.size(); ++i) {
                prepared.args[i] =
                    variable_manager.quote_associative_subscript(std::move(prepared.args[i]));
            }
        }
        if (needs_name && prepared.args.size() > first) {
            literal_utility = literal_utility || (&word == &command.words.front() &&
                                                  (declaration_utility(text) || text == "alias"));
        }
        if (!utility_known) {
            // command, builtin, and exec run the utility that follows their options. Only a
            // declaration utility or alias changes how the operands expand.
            size_t name = first;
            while (name < prepared.args.size() && command_wrapper(prepared.args[name])) {
                ++name;
                while (name < prepared.args.size() && prepared.args[name].size() > 1 &&
                       prepared.args[name].front() == '-' && prepared.args[name] != "--") {
                    ++name;
                }
                name += name < prepared.args.size() && prepared.args[name] == "--" ? 1 : 0;
            }
            if (name < prepared.args.size()) {
                utility_known = true;
                alias_operands = prepared.args[name] == "alias";
                scalar_operands = (alias_operands || declaration_utility(prepared.args[name])) &&
                                  (!config::is_zsh_mode() || literal_utility);
            }
        }
    }

    if (!declaration_trace.empty()) {
        trace_words();
        if (!prefix_trace.empty()) {
            declaration_trace.insert(0, prompt::render_trace_prompt());
            declaration_trace.insert(0, prefix_trace);
        }
        prompt::write_trace_line(declaration_trace);
        prepared.traced = true;
    }
    if (!declaration_arrays.empty()) {
        // Only literal Zsh declarations carry array operands. Apply them in source order
        // after expansion and after the executor installs the redirections.
        std::vector<std::string> args(prepared.args.begin() + static_cast<std::ptrdiff_t>(first),
                                      prepared.args.end());
        prepared.original_text =
            source.substr(command.span.begin, command.span.end - command.span.begin);
        prepared.tree_action = [args = std::move(args), arrays = std::move(declaration_arrays)] {
            return declare_command(args, shell.get(), arrays);
        };
    }
    // The environment of a command has no array elements.
    if (!config::is_posix_mode() && prepared.args.size() > first) {
        for (size_t i = first; i-- > 0;) {
            const std::string target = prepared.args[i].substr(0, prepared.args[i].find('='));
            if (target.find('[') == std::string::npos) {
                continue;
            }
            print_error(
                {ErrorType::INVALID_ARGUMENT, "", "`" + target + "': not a valid identifier", {}});
            prepared.args.erase(prepared.args.begin() + static_cast<std::ptrdiff_t>(i));
            for (auto& substitution : prepared.process_substitutions) {
                substitution.index -= substitution.index > i ? 1 : 0;
            }
            --first;
        }
    }
    prepared.assignment_word_count = first;
    if (words_first && phase == ArgumentPhase::All) {
        prepend_assignments();
    }
}

int ShellScriptInterpreter::run_tree_node(const TreeNode& node) {
    ActiveLineScope line_scope(node.line + 1, node.source, node.command->span.begin);
    if (node.command->kind == syntax::CommandKind::Simple && node.command->words.empty()) {
        if (!node.command->assignments.empty()) {
            if (node.pipeline_size > 1) {
                cjsh_env::set_underscore_variable("");
            }
            if (const auto status = try_tree_assignments(*node.command, node.source, true,
                                                         node.empty_command_status)) {
                return *status;
            }
            Command prepared;
            expand_arguments(*node.command, node.source, prepared);
            prepared.empty_command_status =
                std::exchange(pending_assignment_exit_status, std::nullopt)
                    .value_or(node.empty_command_status);
            return set_last_status(dispatch_arguments(std::move(prepared)));
        }
        return set_last_status(node.empty_command_status);
    }
    compound_header_failed_ = false;
    int status = execute_compound(*node.command, node.source, node.line);
    tree_status_exempt =
        body_checks_status(node.command->kind) && !std::exchange(compound_header_failed_, false);
    // Errexit in the body stops the input of the block that runs this command.
    if (input_stop_depth == block_depth() + 1) {
        status = stop_input(status);
    }
    return status;
}
