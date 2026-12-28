/*
  tree_executor_internal.h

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

#ifndef CJSH_CORE_SRC_INTERPRETER_TREE_EXECUTOR_INTERNAL_H
#define CJSH_CORE_SRC_INTERPRETER_TREE_EXECUTOR_INTERNAL_H

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "parser.h"
#include "parser_utils.h"
#include "shell_dialect.h"
#include "syntax_tree.h"

namespace cjsh::tree_detail {

struct PosixTreeIssue {
    std::string code;
    std::string message;
};

std::optional<PosixTreeIssue> posix_tree_issue(const syntax::List& list, std::string_view source,
                                               bool check_execution);
std::optional<PosixTreeIssue> posix_pipeline_issue(const syntax::Pipeline& pipeline,
                                                   std::string_view source, bool check_execution,
                                                   bool check_builtins = true);

CommandRedirectionType tree_redirection_type(const syntax::Redirection& redirect);
std::string arithmetic_text(std::string_view source, size_t begin, size_t end);
std::string substitution_output(std::string value);

// True for a word that is one <( ) or >( ).
inline bool process_substitution(const syntax::Word& word) {
    return word.parts.size() == 1 &&
           word.parts.front().kind == syntax::WordPartKind::ProcessSubstitution;
}

// The text that an Escape part gives. A line continuation gives nothing. A backslash at the
// end of the input gives a backslash, as in Bash.
inline std::string_view escape_value(std::string_view text) {
    if (text.size() < 2) {
        return text;
    }
    return text[1] == '\n' ? std::string_view() : text.substr(1);
}

inline bool extract_plain_param_name(const syntax::WordPart& part, std::string_view source,
                                     std::string_view& out_name) {
    if (part.kind != syntax::WordPartKind::Parameter || !part.generated_text().empty()) {
        return false;
    }
    const std::string_view raw = source.substr(part.span.begin, part.span.end - part.span.begin);
    if (raw.size() < 2 || raw[0] != '$') {
        return false;
    }
    std::string_view inner;
    if (raw[1] == '{') {
        if (raw.size() < 4 || raw.back() != '}') {
            return false;
        }
        inner = raw.substr(2, raw.size() - 3);
    } else {
        inner = raw.substr(1);
    }
    if (!is_valid_identifier(inner)) {
        return false;
    }
    out_name = inner;
    return true;
}

// Built-in dynamic variables that are always set even under set -u.
inline bool is_dynamic_parameter(std::string_view name) {
    if (name == "PPID" || name == "LINENO" || name == "OPTIND") {
        return true;
    }
    if (config::is_posix_mode()) {
        return false;
    }
    if (name == "RANDOM") {
        return config::shell_dialect() != config::ShellDialect::Cjsh;
    }

    if (config::is_zsh_mode()) {
        return name == "ZSH_SUBSHELL" || name == "SECONDS" || name == "HISTCMD" || name == "UID" ||
               name == "EUID" || name == "GID" || name == "EGID" || name == "OSTYPE" ||
               name == "MACHTYPE";
    }
    if (name == "BASHPID" || name == "BASH_SUBSHELL" || name == "SHELLOPTS" || name == "BASHOPTS" ||
        name == "BASH_COMMAND" || name == "BASH_VERSINFO") {
        return config::uses_bash_variables();
    }
    return name == "SRANDOM" || name == "SECONDS" || name == "EPOCHSECONDS" ||
           name == "EPOCHREALTIME" || name == "HISTCMD" || name == "DIRSTACK" || name == "UID" ||
           name == "EUID" || name == "OSTYPE" || name == "HOSTTYPE" || name == "MACHTYPE";
}

}  // namespace cjsh::tree_detail

#endif
