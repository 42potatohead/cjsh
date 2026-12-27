/*
  local_command.cpp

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

#include "local_command.h"
#include <string>
#include <vector>

#include "builtin.h"
#include "builtin_help.h"
#include "declare_command.h"
#include "parser_utils.h"

#include "error_out.h"
#include "interpreter.h"
#include "shell.h"
#include "shell_dialect.h"
#include "shell_env.h"

int local_command(const std::vector<std::string>& args, Shell* shell) {
    if (config::is_dash_mode()) {
        for (size_t i = 1; i < args.size(); ++i) {
            if (config::rejects_local_option(config::shell_dialect(), args[i])) {
                print_error(
                    {ErrorType::INVALID_ARGUMENT, "local", args[i] + ": bad variable name", {}});
                return cjsh_env::posix_line_error_exit(2);
            }
        }
    } else if (args.size() > 1 && config::rejects_local_option(config::shell_dialect(), args[1])) {
        print_error({ErrorType::INVALID_ARGUMENT,
                     "local",
                     "'local' options are disabled in POSIX mode",
                     {"Use 'local NAME' or 'local NAME=VALUE'"}});
        return 1;
    }

    if (builtin_handle_help(
            args,
            {"Usage: local [-aAIilnprux] NAME[=VALUE] ...",
             "Define local variables within a function scope.",
             "Attributes: -a indexed array, -A associative array, -n nameref,",
             "            -i integer, -l lowercase, -u uppercase,",
             "            -r readonly, -x exported.",
             "-I inherits the value and attributes from the previous scope.",
             "-p prints local variables.",
             "In Bash and dash modes, local - restores set options when the function returns."})) {
        return 0;
    }

    auto* interpreter = shell->get_interpreter();
    if (config::is_dash_mode() && command_prefix_invokes_builtin("local")) {
        for (size_t index = 1; index < args.size(); ++index) {
            const std::string& argument = args[index];
            if (argument != "-" && !argument.empty() &&
                (argument.front() == '-' || argument.front() == '+')) {
                print_error({ErrorType::INVALID_ARGUMENT,
                             "local",
                             argument + ": bad variable name",
                             {}});
                return 2;
            }
            AssignmentOperand operand;
            (void)parse_assignment_operand(argument, operand, false);
            if (!is_valid_identifier(operand.name)) {
                print_error({ErrorType::INVALID_ARGUMENT,
                             "local",
                             operand.name + ": bad variable name",
                             {}});
                return cjsh_env::posix_line_error_exit(2);
            }
        }
        return 0;
    }
    if (interpreter == nullptr || !interpreter->in_function_scope()) {
        print_error({ErrorType::RUNTIME_ERROR, "local", "not available outside of functions", {}});
        return config::is_dash_mode() ? cjsh_env::posix_line_error_exit(2) : 1;
    }

    if (config::is_dash_mode() && args.size() == 1) {
        return 0;
    }

    const int status = declare_command(args, shell);
    if (config::is_dash_mode() && status != 0) {
        if (command_prefix_invokes_builtin()) {
            return cjsh_env::posix_line_error_exit(2);
        }
        interpreter->defer_dash_local_failure();
        return 0;
    }
    return status;
}
