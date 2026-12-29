/*
  zsh_editor.h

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

#ifndef CJSH_CORE_SRC_INTERACTIVE_ZSH_EDITOR_H
#define CJSH_CORE_SRC_INTERACTIVE_ZSH_EDITOR_H

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

class Shell;

class ZshEditor {
   public:
    struct Widget {
        std::string function;
        std::string completion;
        bool builtin = false;
        std::string describe() const;
    };

    const std::map<std::string, Widget>& widgets();
    std::vector<std::string> keymap_names() const;
    int zle(const std::vector<std::string>& args, Shell& owner);
    int bindkey(const std::vector<std::string>& args, Shell& owner);

   private:
    std::map<std::string, Widget> functions;
    int list_widgets(const std::vector<std::string>& args, size_t first, bool all, bool commands);
    struct Binding {
        std::string target;
        bool macro = false;
        bool custom = false;
    };
    size_t map_buckets = 7;
    std::vector<std::string> map_order;
    struct Keymap {
        std::string name;
        std::map<std::string, Binding> bindings;
    };
    std::map<std::string, std::shared_ptr<Keymap>> maps;
    void reset_maps();
    int list_maps(const std::vector<std::string>& args, size_t first, bool commands) const;
    static void list_keys(const Keymap& map, const std::string& name, bool commands,
                          const std::string& prefix);
    void set_keymap(const std::string& name, std::shared_ptr<Keymap> map);
};

#endif  // CJSH_CORE_SRC_INTERACTIVE_ZSH_EDITOR_H
