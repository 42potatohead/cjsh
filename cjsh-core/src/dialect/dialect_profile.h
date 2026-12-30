/*
  dialect_profile.h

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

#ifndef CJSH_CORE_SRC_DIALECT_DIALECT_PROFILE_H
#define CJSH_CORE_SRC_DIALECT_DIALECT_PROFILE_H

#include <array>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dialect.h"
#include "grammar_rules.h"
#include "shell_option.h"

class BuiltinTable;
struct DialectOptions;
struct DialectJobs;
struct DialectExpansion;
class DialectEditor;
class DialectHistory;
class DialectModules;
class DialectRedirections;
struct Command;
class VariableManager;

namespace config {

struct CharacterWidth {
    size_t length;
    bool printable;
};

struct ParameterTie {
    const char* scalar;
    const char* array;
};

struct DialectParameters {
    using Predicate = bool (*)(std::string_view);
    using Lookup = bool (*)(const VariableManager&, std::string_view);

    Predicate dynamic;
    Lookup has_scalar;
    std::string (*read_scalar)(const VariableManager&, std::string_view);
    Lookup has_array;
    std::vector<std::string> (*read_array)(const VariableManager&, std::string_view);
    Predicate assignable = nullptr;
    Predicate requires_elements = nullptr;
    Predicate omit_declaration = nullptr;
    const char* command = nullptr;
    const char* writable_subshell = nullptr;
    std::initializer_list<const char*> listed{};
};

extern const DialectParameters shell_parameters;
bool readonly_shell_parameter(std::string_view name);

struct DialectHooks {
    const char* array_suffix = nullptr;
    const char* exit = nullptr;
    const char* add_history = nullptr;
    bool preexec_command_forms = false;
};

struct DialectPolicy {
    bool posix_grammar = false;
    bool extended_assignments = false;
    bool assignment_failure_aborts_list = false;
    bool brace_expansion = false;
    bool one_based_arrays = false;
    bool default_word_split = true;
    bool nomatch_errors = false;
    bool zsh_globbing = false;
    bool supplies_pipestatus = true;
    bool pipestatus_array = false;
    bool extended_dynamic_vars = false;
    bool shell_option_variables = false;
    bool positional_parameters = false;
    bool dynamic_random = false;
    bool dynamic_comp_wordbreaks = false;
    bool namerefs = false;
    bool reports_bad_subscripts = false;
    bool posix_job_notices = false;
    bool posix_signal_defaults = false;
    bool home_from_passwd = false;
    bool scoped_eval_and_source = false;
    bool interactive_aliases_only = false;
    bool interactive_huponexit = false;
    bool reject_extra_unalias_operands = false;
    bool intercept_builtin_help = false;
    bool recover_failed_exec = false;
    bool show_errexit_severity = false;
    bool expand_command_aliases = false;
    bool preserve_substitution_quotes = false;
    bool smart_cd = false;
    bool reject_alias_paths = false;
    bool allow_empty_builtin = false;
    bool discard_special_assignments = false;
    bool reject_dash_paths = false;
    bool print_all_declarations = false;
    bool local_option_snapshot = false;
    bool report_invalid_regex = false;
    bool print_export_declarations = false;
    bool unset_functions_by_default = false;
    bool numbered_history = false;
    bool job_error_status_one = false;
    bool signal_table = false;
    bool truncate_printf_nul = false;
    bool option_error_status_two = false;
    bool list_functions_with_set = false;
    bool reject_errexit_severity = false;
    bool quiet_shift = false;
    bool inherit_substitution_traps = false;
    bool prefix_signal_names = false;
    bool list_installed_traps_only = false;
    bool command_any_match = false;
    bool multiple_limits = false;
    bool reusable_symbolic_mask = false;
    bool hash_order = false;
    bool trace_array_source = false;
    bool print_job_syntax = false;
    bool eval_caller_line = false;
    bool verbose_eval = false;
    bool clear_substitution_errexit = false;
    bool assignment_tilde = false;
    bool expand_declaration_words = false;
    bool split_positional_empty_ifs = false;
    bool literal_tilde_separator = false;
    bool expand_redirect_globs = false;
    bool inherit_local_attributes = false;
    bool local_nameref = false;
    bool local_unset = false;
    bool report_missing_subscript = false;
    bool readonly_pipeline_lookup = false;
    bool complete_hostnames = false;
    bool pre_execution_prompt = false;
    bool check_window_option = false;
    bool suppress_first_boot = false;
    bool check_hash_option = false;
    bool skip_readonly_prefix = false;
    bool fatal_assignment_errors = false;
    bool readonly_ppid = false;
    bool extended_aliases = false;
    bool literal_builtin_operand = false;
    bool optional_posix_builtins = false;
    bool directory_stack_options = false;
    bool typeset_attributes = false;
    bool regex_match_arrays = false;
    bool echo_escapes = false;
    bool literal_eval_operands = false;
    bool login_exec = false;
    bool arithmetic_exit = false;
    bool local_getopts = false;
    bool top_level_local = false;
    bool multibyte_printf = false;
    bool extended_printf_formats = false;
    bool extended_read = false;
    bool fatal_option_errors = false;
    bool arithmetic_shift = false;
    bool function_arg_zero = false;
    bool strict_test_operands = false;
    bool scoped_traps = false;
    bool whence_options = false;
    bool compact_umask = false;
    bool terminal_parameters = false;
    bool detach_async_input = false;
    bool validate_descriptors = false;
    bool require_append_target = false;
    bool explicit_path_errors = false;
    bool argv0 = false;
    bool trace_redirections = false;
    bool hash_paths = false;
    bool allow_clobber_empty = false;
    bool plain_errors = false;
    bool evaluation_stack = false;
    bool try_blocks = false;
    bool group_parameters = false;
    bool short_machine_names = false;
    bool nul_ifs = false;
    bool stop_readonly_assignment = false;
    bool extended_brace_ranges = false;
    bool unset_status_zero = false;
    bool extended_patterns = false;
    bool multiline_functions = false;
    bool source_error_context = false;
    bool stop_failed_expansion = false;
    bool function_relative_lines = false;
    bool dense_arrays = false;
    bool floating_arithmetic = false;
    bool quote_function_names = false;
    bool equals_expansion = false;
    bool array_conditions = false;
    bool loop_error_status_two = false;
    bool pipeline_words_first = false;
    bool tail_exec_groups = false;
    bool implicit_redirect_command = false;
    bool redirect_before_assignment = false;
    bool scoped_prefixes = false;
    bool parse_eval_as_unit = false;
    bool retain_nul = false;
    bool retain_empty_fields = false;
    bool late_braces = false;
    bool join_arrays_with_ifs = false;
    int invocation_error_status = 2;
    int syntax_error_status = 2;
    int sourced_syntax_error_status = 2;
    ShellOption extended_glob_option = ShellOption::Extglob;
};

struct DialectProfile {
    ShellDialect id;
    const char* name;
    const char* label;
    const char* description;
    const char* alias = nullptr;
    std::optional<std::string> (*prompt_callback)(const std::string&) = nullptr;
    std::string (*decode_prompt)(std::string, bool) = nullptr;
    const BuiltinTable* builtins = nullptr;
    const DialectOptions* options = nullptr;
    std::unique_ptr<DialectEditor> (*editor)() = nullptr;
    std::unique_ptr<DialectHistory> (*history)() = nullptr;
    std::unique_ptr<DialectModules> (*modules)() = nullptr;
    const DialectParameters* parameters = nullptr;
    bool (*readonly_parameter)(std::string_view) = nullptr;
    const char* (*default_parameter)(std::string_view) = nullptr;
    ParameterTie (*parameter_tie)(std::string_view) = nullptr;
    std::string_view (*prompt_peer)(std::string_view) = nullptr;
    void (*initialize_environment)(const char* user) = nullptr;
    std::unique_ptr<DialectRedirections> (*redirections)(const Command&) = nullptr;
    const DialectJobs* jobs = nullptr;
    const DialectExpansion* expansion = nullptr;
    CharacterWidth (*character_width)(std::string_view) = nullptr;
    DialectHooks hooks{};
    DialectPolicy policy{};
    syntax::GrammarRules grammar{id};
    std::array<bool, static_cast<size_t>(DialectFeature::Count)> features{};
    std::array<bool, static_cast<size_t>(ShellOption::Count)> option_defaults{};

    constexpr DialectProfile(ShellDialect dialect, const char* selector, const char* display_name,
                             const char* summary, const char* alternate = nullptr)
        : id(dialect), name(selector), label(display_name), description(summary), alias(alternate) {
        enable({ShellOption::Globskipdots, ShellOption::Hashall, ShellOption::Globasciiranges,
                ShellOption::Sourcepath});
    }

    constexpr const char* invocation() const {
        return alias ? alias : name;
    }

    constexpr bool option_default(ShellOption option) const {
        return option_defaults[static_cast<size_t>(option)];
    }

    constexpr void enable(std::initializer_list<DialectFeature> groups) {
        for (const auto group : groups) {
            features[static_cast<size_t>(group)] = true;
        }
    }

    constexpr void enable(std::initializer_list<ShellOption> options) {
        for (const auto option : options) {
            option_defaults[static_cast<size_t>(option)] = true;
        }
    }

    constexpr void enable_extensions() {
        policy.extended_assignments = true;
        policy.brace_expansion = true;
        policy.extended_dynamic_vars = true;
        policy.namerefs = true;
        grammar.enable_extensions();
        grammar.extended_glob = true;
        grammar.time_keyword = true;
        grammar.named_descriptor = true;
        grammar.quotes_in_double_quoted_parameter = true;
        grammar.bracket_arithmetic = true;
        grammar.control_escape_takes_quote = false;
    }
};

}  // namespace config

#endif  // CJSH_CORE_SRC_DIALECT_DIALECT_PROFILE_H
