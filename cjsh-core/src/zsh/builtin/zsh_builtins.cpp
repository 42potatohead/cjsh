/*
  zsh_builtins.cpp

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

#include <array>
#include <string>
#include <vector>

#include "builtin.h"
#include "builtin_help.h"
#include "declare_command.h"
#include "dialect_builtins.h"
#include "echo_command.h"
#include "interpreter.h"
#include "read_command.h"
#include "shell.h"
#include "zsh_editor.h"
#include "shell_env.h"
#include "type_which_command.h"
#include "zsh_dialect.h"
#include "zsh_modules.h"
#include "zsh_options.h"

namespace {

int zsh_functions(Built_ins& state, const std::vector<std::string>& args) {
    if ((args.front() == "autoload" &&
         builtin_handle_help(args, {"Usage: autoload [-Uzk] [+X] FUNCTION ...",
                                    "Load a function from fpath on its first call.",
                                    "Use +X to load the definition now."})) ||
        (args.front() == "functions" &&
         builtin_handle_help(args, {"Usage: functions [-m] [FUNCTION ...]",
                                    "List function definitions. Use -m to match patterns."})) ||
        (args.front() == "unfunction" &&
         builtin_handle_help(args, {"Usage: unfunction [-m] FUNCTION ...",
                                    "Remove functions. Use -m to match patterns."}))) {
        return 0;
    }
    return zsh_functions_command(*state.owner_shell()->get_interpreter(), args);
}

constexpr std::array<BuiltinEntry, 16> kBuiltins = {{
    {"autoload", &zsh_functions, kFlagNone},
    {"bindkey", [](Built_ins& s, const std::vector<std::string>& a) {
        auto& owner = *s.owner_shell();
        if (builtin_handle_help(a, {"Usage: bindkey [-M KEYMAP] [-rs] [KEY [WIDGET] ...]",
                                    "List or change key bindings in Zsh mode.",
                                    "Use -r to remove bindings. Use -s to bind a sequence of keys."})) {
            return 0;
        }
        return zsh_editor(owner).bindkey(a, owner);
    }, kFlagNone},
    {"compadd", [](Built_ins& s, const std::vector<std::string>& a) {
        auto& owner = *s.owner_shell();
        if (builtin_handle_help(a, {"Usage: compadd [-QfUak] [-P PREFIX] [-S SUFFIX] -- WORD ...",
                                    "Add matches to the current Zsh completion.",
                                    "Use -a for array values. Use -k for array keys.",
                                    "Use -F ARRAY to exclude matches. Use -d ARRAY for labels.",
                                    "Use -O ARRAY to collect words or -A ARRAY to collect quoted matches.",
                                    "Use -D ARRAY to keep entries for matching words."})) {
            return 0;
        }
        return zsh_editor(owner).compadd(a, owner);
    }, kFlagNone, config::DialectFeature::Shared, [] { return shell && zsh_modules(*shell).has_compadd(); }},
    {"emulate",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::emulate_command(a, s.owner_shell()); },
     kFlagNone},
    {"float",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::declare_command(a, s.owner_shell()); },
     kFlagNone},
    {"functions", &zsh_functions, kFlagNone},
    {"getln",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::read_command(a, s.owner_shell()); },
     kFlagNone},
    {"integer",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::declare_command(a, s.owner_shell()); },
     kFlagNone},
    {"print", [](Built_ins&, const std::vector<std::string>& a) { return ::print_command(a); },
     kFlagNone},
    {"setopt",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::setopt_command(a, s.owner_shell()); },
     kFlagNone},
    {"strftime", [](Built_ins& s, const std::vector<std::string>& a) { return ::strftime_command(a, *s.owner_shell()); }, kFlagNone, config::DialectFeature::Shared, [] {
        return shell && zsh_modules(*shell).enabled("zsh/datetime", "b:strftime");
    }},
    {"unfunction", &zsh_functions, kFlagNone},
    {"unsetopt",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::setopt_command(a, s.owner_shell()); },
     kFlagNone},
    {"whence",
     [](Built_ins& s, const std::vector<std::string>&
                          a) { return ::type_command(a, s.owner_shell()); },
     kFlagNone},
    {"zle", [](Built_ins& s, const std::vector<std::string>& a) {
        auto& owner = *s.owner_shell();
        if (builtin_handle_help(a, {"Usage: zle [-lL] | -N WIDGET [FUNCTION] | WIDGET [ARGUMENT ...]",
                                    "Register, list or run Zsh line editor widgets.",
                                    "Use -D to remove a widget. Use -A to copy a widget.",
                                    "Use -F FD HANDLER to monitor a file descriptor.",
                                    "Add -w for a widget. Use -FL to list handlers.",
                                    "Use -F FD to remove the handler."})) {
            return 0;
        }
        return zsh_editor(owner).zle(a, owner);
    }, kFlagNone},
    {"zmodload", [](Built_ins& s, const std::vector<std::string>& a) {
        auto& owner = *s.owner_shell();
        return zsh_modules(owner).command(a, owner);
    }, kFlagNone},
}};

}  // namespace

constexpr BuiltinTable config::zsh_builtins{kBuiltins};
