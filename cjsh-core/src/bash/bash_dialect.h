/*
  bash_dialect.h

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

#ifndef CJSH_CORE_SRC_BASH_BASH_DIALECT_H
#define CJSH_CORE_SRC_BASH_BASH_DIALECT_H

#include "dialect.h"
#include "dialect_profile.h"
#include "shell_option.h"

namespace config {

std::optional<std::string> bash_prompt_callback(const std::string& text);

constexpr DialectProfile bash_profile(DialectProfile profile) {
    profile.enable_extensions();
    profile.parameters = &shell_parameters;
    profile.readonly_parameter = readonly_shell_parameter;
    profile.prompt_callback = bash_prompt_callback;
    profile.enable(
        {DialectFeature::ExtensionBuiltins, DialectFeature::ShoptOptions, DialectFeature::CdableVars});
    auto& policy = profile.policy;
    policy.reject_alias_paths = true;
    policy.allow_empty_builtin = true;
    policy.discard_special_assignments = true;
    policy.reject_dash_paths = true;
    policy.print_all_declarations = true;
    policy.local_option_snapshot = true;
    policy.report_invalid_regex = true;
    policy.print_export_declarations = true;
    policy.unset_functions_by_default = true;
    policy.numbered_history = true;
    policy.job_error_status_one = true;
    policy.signal_table = true;
    policy.extended_printf_formats = true;
    policy.truncate_printf_nul = true;
    policy.option_error_status_two = true;
    policy.list_functions_with_set = true;
    policy.reject_errexit_severity = true;
    policy.quiet_shift = true;
    policy.inherit_substitution_traps = true;
    policy.prefix_signal_names = true;
    policy.list_installed_traps_only = true;
    policy.command_any_match = true;
    policy.multiple_limits = true;
    policy.reusable_symbolic_mask = true;
    policy.hash_order = true;
    policy.trace_array_source = true;
    policy.print_job_syntax = true;
    policy.eval_caller_line = true;
    policy.verbose_eval = true;
    policy.clear_substitution_errexit = true;
    policy.assignment_tilde = true;
    policy.expand_declaration_words = true;
    policy.split_positional_empty_ifs = true;
    policy.literal_tilde_separator = true;
    policy.expand_redirect_globs = true;
    policy.inherit_local_attributes = true;
    policy.local_nameref = true;
    policy.local_unset = true;
    policy.report_missing_subscript = true;
    policy.readonly_pipeline_lookup = true;
    policy.complete_hostnames = true;
    policy.pre_execution_prompt = true;
    policy.check_window_option = true;
    policy.suppress_first_boot = true;
    policy.check_hash_option = true;
    policy.skip_readonly_prefix = true;
    policy.fatal_assignment_errors = true;
    policy.readonly_ppid = true;
    policy.assignment_failure_aborts_list = true;
    policy.pipestatus_array = true;
    policy.shell_option_variables = true;
    policy.dynamic_random = true;
    policy.dynamic_comp_wordbreaks = true;
    policy.reports_bad_subscripts = true;
    policy.posix_job_notices = true;
    policy.interactive_aliases_only = true;
    profile.grammar.condition_extended_glob = true;
    profile.grammar.require_assignment_builtin = true;
    profile.enable({ShellOption::Promptvars, ShellOption::Checkwinsize,
                    ShellOption::PatsubReplacement, ShellOption::Cmdhist, ShellOption::Progcomp,
                    ShellOption::Hostcomplete, ShellOption::InteractiveComments});
    return profile;
}

inline constexpr auto bash_dialect = bash_profile({ShellDialect::Bash, "bash", "Bash", "Use experimental Bash 5.3 script semantics"});

}  // namespace config

#endif  // CJSH_CORE_SRC_BASH_BASH_DIALECT_H
