/*
  zsh_dialect.h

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

#ifndef CJSH_CORE_SRC_ZSH_ZSH_DIALECT_H
#define CJSH_CORE_SRC_ZSH_ZSH_DIALECT_H

#include <string>
#include <vector>

#include "dialect.h"
#include "dialect_profile.h"
#include "shell_option.h"

class ShellScriptInterpreter;
int zsh_functions_command(ShellScriptInterpreter& interpreter, const std::vector<std::string>& args);

namespace prompt {
std::string decode_zsh_prompt(std::string text, bool use_options);
}

namespace config {

extern const BuiltinTable zsh_builtins;
extern const DialectOptions zsh_option_set;
extern const DialectJobs zsh_jobs;
extern const DialectExpansion zsh_expansion;
std::unique_ptr<DialectEditor> make_zsh_editor();
std::unique_ptr<DialectRedirections> make_zsh_redirections(const Command& command);
std::unique_ptr<DialectHistory> make_zsh_history();
std::unique_ptr<DialectModules> make_zsh_modules();
inline bool is_command_trace_array(std::string_view name) {
    return name == "funcstack" || name == "functrace" || name == "funcfiletrace" ||
           name == "funcsourcetrace";
}

extern const DialectParameters zsh_parameters;
bool readonly_zsh_parameter(std::string_view name);
bool is_readonly_zsh_module_parameter(std::string_view name);
const char* zsh_default_parameter(std::string_view name);
ParameterTie zsh_parameter_tie(std::string_view name);
std::string_view prompt_peer(std::string_view name);
void initialize_zsh_environment(const char* user);
CharacterWidth zsh_character_width(std::string_view text);
inline constexpr const char* zsh_functions_dir = "/usr/share/cjsh/functions";

constexpr DialectProfile zsh_profile(DialectProfile profile) {
    profile.enable_extensions();
    profile.builtins = &zsh_builtins;
    profile.options = &zsh_option_set;
    profile.jobs = &zsh_jobs;
    profile.expansion = &zsh_expansion;
    profile.editor = make_zsh_editor;
    profile.redirections = make_zsh_redirections;
    profile.history = make_zsh_history;
    profile.hooks = {"_functions", "zshexit", "zshaddhistory", true};
    profile.modules = make_zsh_modules;
    profile.parameters = &zsh_parameters;
    profile.readonly_parameter = readonly_zsh_parameter;
    profile.default_parameter = zsh_default_parameter;
    profile.parameter_tie = zsh_parameter_tie;
    profile.prompt_peer = prompt_peer;
    profile.initialize_environment = initialize_zsh_environment;
    profile.character_width = zsh_character_width;
    profile.decode_prompt = prompt::decode_zsh_prompt;
    profile.enable(
        {DialectFeature::EmulationOptions, DialectFeature::CdableVars});
    auto& policy = profile.policy;
    policy.extended_aliases = true;
    policy.literal_builtin_operand = true;
    policy.optional_posix_builtins = true;
    policy.directory_stack_options = true;
    policy.typeset_attributes = true;
    policy.regex_match_arrays = true;
    policy.echo_escapes = true;
    policy.literal_eval_operands = true;
    policy.login_exec = true;
    policy.arithmetic_exit = true;
    policy.local_getopts = true;
    policy.top_level_local = true;
    policy.multibyte_printf = true;
    policy.extended_printf_formats = true;
    policy.extended_read = true;
    policy.fatal_option_errors = true;
    policy.arithmetic_shift = true;
    policy.function_arg_zero = true;
    policy.strict_test_operands = true;
    policy.scoped_traps = true;
    policy.whence_options = true;
    policy.compact_umask = true;
    policy.terminal_parameters = true;
    policy.detach_async_input = true;
    policy.validate_descriptors = true;
    policy.require_append_target = true;
    policy.explicit_path_errors = true;
    policy.argv0 = true;
    policy.trace_redirections = true;
    policy.hash_paths = true;
    policy.allow_clobber_empty = true;
    policy.plain_errors = true;
    policy.evaluation_stack = true;
    policy.try_blocks = true;
    policy.group_parameters = true;
    policy.short_machine_names = true;
    policy.nul_ifs = true;
    policy.stop_readonly_assignment = true;
    policy.extended_brace_ranges = true;
    policy.unset_status_zero = true;
    policy.extended_patterns = true;
    policy.multiline_functions = true;
    policy.source_error_context = true;
    policy.stop_failed_expansion = true;
    policy.function_relative_lines = true;
    policy.dense_arrays = true;
    policy.floating_arithmetic = true;
    policy.quote_function_names = true;
    policy.equals_expansion = true;
    policy.array_conditions = true;
    policy.loop_error_status_two = true;
    policy.pipeline_words_first = true;
    policy.tail_exec_groups = true;
    policy.implicit_redirect_command = true;
    policy.redirect_before_assignment = true;
    policy.scoped_prefixes = true;
    policy.parse_eval_as_unit = true;
    policy.retain_nul = true;
    policy.retain_empty_fields = true;
    policy.late_braces = true;
    policy.join_arrays_with_ifs = true;
    policy.one_based_arrays = true;
    policy.default_word_split = false;
    policy.nomatch_errors = true;
    policy.zsh_globbing = true;
    policy.supplies_pipestatus = false;
    policy.positional_parameters = true;
    policy.dynamic_random = true;
    policy.posix_signal_defaults = true;
    policy.home_from_passwd = true;
    policy.extended_glob_option = ShellOption::KshGlob;
    policy.syntax_error_status = 1;
    policy.sourced_syntax_error_status = 126;

    auto& grammar = profile.grammar;
    grammar.background_separator = true;
    grammar.check_zsh_substitutions = true;
    grammar.short_loops = true;
    grammar.zsh_loops = true;
    grammar.zsh_groups = true;
    grammar.zsh_background = true;
    grammar.zsh_functions = true;
    grammar.zsh_parameters = true;
    grammar.zsh_assignments = true;
    grammar.zsh_globs = true;
    grammar.zsh_redirections = true;
    grammar.zsh_regex = true;

    profile.enable(
        {ShellOption::Lastpipe,   ShellOption::Rcs,           ShellOption::BadPattern,
         ShellOption::ShortLoops, ShellOption::PromptPercent, ShellOption::AppendHistory,
         ShellOption::Multibyte,  ShellOption::Multios,       ShellOption::FunctionArgZero,
         ShellOption::CaseMatch,  ShellOption::Equals,        ShellOption::GlobalExport,
         ShellOption::BgNice,     ShellOption::CheckJobs,     ShellOption::CheckRunningJobs,
         ShellOption::AutoList,   ShellOption::AutoMenu,      ShellOption::ListAmbiguous,
         ShellOption::Beep,       ShellOption::ListTypes,     ShellOption::Notify,
         ShellOption::Globstar,   ShellOption::Huponexit});
    return profile;
}

inline constexpr auto zsh_dialect = zsh_profile({ShellDialect::Zsh, "zsh", "Zsh", "Use Zsh script semantics"});

}  // namespace config

#endif  // CJSH_CORE_SRC_ZSH_ZSH_DIALECT_H
