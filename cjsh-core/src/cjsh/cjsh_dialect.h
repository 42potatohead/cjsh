/*
  cjsh_dialect.h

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

#ifndef CJSH_CORE_SRC_CJSH_CJSH_DIALECT_H
#define CJSH_CORE_SRC_CJSH_CJSH_DIALECT_H

#include "dialect.h"
#include "dialect_profile.h"
#include "shell_option.h"

namespace config {

constexpr DialectProfile cjsh_profile(DialectProfile profile) {
    profile.enable_extensions();
    profile.parameters = &shell_parameters;
    profile.readonly_parameter = readonly_shell_parameter;
    auto& policy = profile.policy;
    policy.reject_extra_unalias_operands = true;
    policy.intercept_builtin_help = true;
    policy.recover_failed_exec = true;
    policy.show_errexit_severity = true;
    policy.expand_command_aliases = true;
    policy.preserve_substitution_quotes = true;
    policy.smart_cd = true;
    profile.enable({DialectFeature::ExtensionBuiltins});
    profile.policy.shell_option_variables = true;
    profile.policy.reports_bad_subscripts = true;
    profile.policy.home_from_passwd = true;
    profile.policy.scoped_eval_and_source = true;
    profile.policy.interactive_huponexit = true;
    profile.policy.invocation_error_status = 1;
    profile.grammar.reject_in_loop_variable = true;
    profile.grammar.auto_background = true;
    profile.grammar.compact_function_body = true;
    profile.grammar.relaxed_compound_lists = true;
    profile.enable({ShellOption::Autocd, ShellOption::InteractiveComments});
    return profile;
}

inline constexpr auto cjsh_dialect = cjsh_profile({ShellDialect::Cjsh, "cjsh", "cjsh", "Use native cjsh semantics"});

}  // namespace config

#endif  // CJSH_CORE_SRC_CJSH_CJSH_DIALECT_H
