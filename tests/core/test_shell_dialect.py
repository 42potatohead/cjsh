#!/usr/bin/env python3

# test_shell_dialect.py
#
# This file is part of cjsh, CJ's Shell
#
# MIT License
#
# Copyright (c) 2026 Caden Finley
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""Shell dialect selection, option behavior, and script dispatch."""

import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile


def run(shell, prefix, script, source="command", extra=(), argv0=None):
    with tempfile.TemporaryDirectory(prefix="cjsh-dialect-test-") as tmp:
        root = Path(tmp)
        (root / "nested").mkdir()
        env = {"HOME": tmp, "PATH": "/usr/bin:/bin", "LC_ALL": "C", "TERM": "dumb"}
        if "--no-config" not in prefix:
            (root / ".cjshenv").write_text("echo native-startup\n")
            for name in (".bashrc", ".bash_profile", "bash_env"):
                (root / name).write_text("echo bash-startup\n")
            env["BASH_ENV"] = str(root / "bash_env")
        argv = [argv0 or shell, *prefix, *extra]
        data = None
        if source == "command":
            argv += ["-c", script]
        elif source == "eval":
            argv += ["-c", "eval " + shlex.quote(script)]
        elif source == "stdin":
            data = script
        else:
            name = "script.cjsh" if source.startswith("cjsh") else "script"
            (root / name).write_text(script)
            if source == "file":
                argv += [name]
            elif source == "dot":
                argv += ["-c", ". ./script"]
            elif source == "source":
                argv += ["-c", ". ./script; cjshopt dialect status"]
            else:
                argv += ["-c", "./script.cjsh" + ("; :" if source == "cjsh_compound" else "")]
        # The dialect cases supply the script and flags for the selected binary.
        # nosemgrep: dangerous-subprocess-use-tainted-env-args
        proc = subprocess.Popen(argv, executable=shell, cwd=tmp, env=env, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, start_new_session=True)
        try:
            stdout, stderr = proc.communicate(data, timeout=8)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.communicate()
            raise AssertionError(f"timeout: {argv}")
        return proc.returncode, stdout, stderr


# dash 0.5.13.6, ksh 93u+m/1.0.10, and Zsh 5.9.
SHARED_CASES = [
    ('echo "${BASH_VERSINFO-na}:${BASHPID-na}:${BASH_SUBSHELL-na}:${BASH_COMMAND-na}"; '
     'f() { echo "${BASH_SOURCE-na}:${BASH_LINENO-na}:${FUNCNAME-na}"; }; f', "na:na:na:na\nna:na:na\n"),
    ('SHELLOPTS=one; BASHOPTS=two; BASH_VERSINFO=three; echo "$SHELLOPTS:$BASHOPTS:$BASH_VERSINFO"',
     "one:two:three\n"),
    ('echo "$((08)) $((010)) $((0x10)) $((2#11))"', "8 10 16 3\n"),
    ('x=.25; [[ $x -gt 0 ]] && echo yes; [[ .99 -lt 1 ]] && echo yes', "yes\nyes\n"),
    ('typeset -F x; x+=2.5; echo "$x"; ((x=3)); echo "$x"', "2.5000000000\n3.0000000000\n"),
    ('x=1.75; y=x; echo "$((y+.5))"', "2.25\n"),
    ('typeset -F x=1.5; x+=2.25; echo "$x"; x=2; echo "$x"', "3.7500000000\n2.0000000000\n"),
    ('((.25)) && echo true; ((0.0)) || echo false', "true\nfalse\n"),
    ('x=before; echo after | read x; echo "$x"', "after\n"),
    (r'print -nr -- "a\tb"; print "c\td"', "a\\tbc\td\n"),
    ('whence print; whence -v print', "print\nprint is a shell builtin\n"),
    ('set -A a one "two words"; printf "<%s>" "${a[@]}"', "<one><two words>"),
    ('x=1.5; n=$((x*2 + .125)); echo "$n:$((1.5e1 / 4))"', "3.125:3.75\n"),
    ('echo "$((.5 < 1 && 0.25 != 0.0)) $((1 ? -2.75 : 1.0/0))"', "1 -2.75\n"),
]
SCRIPT_CASES = {
    "dash": [
        ('x=2; echo "$((++x)):$x/$((--x)):$x"', "2:2/2:2\n"),
        ('set -euaCf; case $- in *uaC*fe*) echo ok;; esac', "ok\n"),
        ('case $- in *h*) echo unexpected;; *) echo ok;; esac', "ok\n"),
        ('x=outer; f() { local x; echo "$x"; x=inner; }; f; echo "$x"', "outer\nouter\n"),
        ('f() { local -; set -u; }; f; echo "${x-unset}"', "unset\n"),
        ('f() { local -; set -o pipefail; false | true; echo "$?"; }; f; false | true; echo "$?"', "1\n0\n"),
        ('x=before; echo after | read x; echo "$x"', "before\n"),
        (r'echo -n -n "a\tb"; echo -e x; echo "$(echo -e y)"', "-n a\tb-e x\n-e y\n"),
        ('echo "${POSIXLY_CORRECT-unset}"', "unset\n"),
    ],
    "ksh93": SHARED_CASES + [
        ('a=foo; foo=bar; echo "${!a}"', "a\n"),
        ('foo=bar; typeset -n ref=foo; echo "${!ref}"', "foo\n"),
        ('i=1; a=(zero one two); typeset -n ref="a[i]"; i=2; echo "$ref"; '
         'ref=changed; echo "${a[1]}:${a[2]}"', "one\nchanged:two\n"),
        ('typeset -A a=([x]=one [y]=two); i=x; typeset -n ref="a[$i]"; '
         'i=y; echo "$ref"', "one\n"),
        ('unset a; echo "${!a:-fallback}"', "a\n"),
        ('i=5; a=([i]=ABC [X]=x); echo "${!a[@]}:${a[i]}:${a[X]}"', "X i:ABC:x\n"),
        ('i=5; typeset -a a; a=([i]=ABC [X]=x); echo "${!a[@]}:${a[i]}:${a[X]}"',
         "X i:ABC:x\n"),
        ('v="1 2 3"; a=($v [i]=$v); typeset -p a; echo "${!a[@]}:${a[3]}:${a[5]}"',
         "typeset -a a=(1 2 3 '[i]=1' 2 3)\n0 1 2 3 4 5:[i]=1:3\n"),
        ('a=(old); a+=([5]=x); typeset -p a; echo "${!a[@]}:${a[1]}:${a[5]}"',
         "typeset -a a=(old '[5]=x')\n0 1:[5]=x:\n"),
        ('a+=([foo]=z); typeset -p a; echo "${!a[@]}:${a[foo]}"',
         "typeset -A a=([foo]=z)\nfoo:z\n"),
        ('typeset -a a; a+=([foo]=z); typeset -p a; echo "${!a[@]}:${a[0]}"',
         "typeset -a a=(z)\n0:z\n"),
        ('typeset empty; typeset -p empty; typeset x=foo; '
         'typeset -x exported="two words"; typeset -i n=1+2; '
         'typeset -a a=(one "two words"); typeset -p x exported n a',
         "x=foo\ntypeset -x exported='two words'\ntypeset -i n=3\n"
         "typeset -a a=(one 'two words')\n"),
        ('typeset -x -i n=1+2; typeset -u u=foo; typeset -p n u; '
         'typeset -l -u x=foo; x=bar; typeset -u -l y=FOO; y=BAR; echo "$x:$y"',
         "typeset -x -i n=3\ntypeset -u u=FOO\nBAR:bar\n"),
        ('typeset -F 3 x=1.234567; echo "$x"; typeset -p x; '
         'typeset -F0 whole=3.7; echo "$whole"; typeset -p whole',
         "1.235\ntypeset -F 3 x=1.235\n4\ntypeset -F 0 whole=4\n"),
        ('typeset -A assoc=([k]=v); key=k; '
         "test -v assoc[$key]; echo unquoted_test=$?; [[ -v assoc[$key] ]]; "
         "echo unquoted_bracket=$?; test -v 'assoc[$key]'; echo quoted_test=$?; "
         "[[ -v 'assoc[$key]' ]]; echo quoted_bracket=$?",
         "unquoted_test=0\nunquoted_bracket=0\nquoted_test=1\nquoted_bracket=1\n"),
        ('typeset declared=(); typeset -C explicit; typeset -p declared explicit',
         "typeset -C declared=()\ntypeset -C explicit=()\n"),
        ('a=(); typeset -p a; echo "<${a}>:<${a[0]}>:${!a[@]}:${#a[@]}"',
         "typeset -C a=()\n<(\n)>:<(\n)>:0:1\n"),
        ('a=(); a+=([foo]=z); typeset -p a; '
         'echo "<${a[0]}>:<${a[foo]}>:${!a[@]}"',
         "typeset -A a=([0]=() [foo]=z)\n<(\n)>:<z>:0 foo\n"),
        ('a=(); a+=(x y); typeset -p a; echo "${!a[@]}:<${a[1]}>:<${a[2]}>"',
         "typeset -a a=([1]=x [2]=y)\n1 2:<x>:<y>\n"),
        ('a=(); a+=z; typeset -p a; echo "<$a>:${!a[@]}"', "a=z\n<z>:0\n"),
        ('typeset -A foo=([key]=value1); foo=([key]="${foo[key]} value2"); '
         'echo "<${foo[key]}>"', "< value2>\n"),
        ('typeset -a a=(old); a=([0]="${a[0]} new"); echo "<${a[0]}>"',
         "< new>\n"),
        ('typeset -a a=(old); a=(x "${a[0]}"); echo "<${a[0]}>:<${a[1]}>"',
         "<x>:<old>\n"),
        ('typeset -A foo=([key]=value1); foo+=([key]="${foo[key]} value2"); '
         'echo "<${foo[key]}>"', "<value1 value2>\n"),
        ('typeset -A foo=([key]=value1); typeset -A foo=([key]="${foo[key]} value2"); '
         'echo "<${foo[key]}>"', "< value2>\n"),
        ('typeset -A m=([old]=v); m=(one foo); typeset -p m',
         "typeset -a m=(one foo)\n"),
        ('typeset -A m=([old]=v); '
         'm=([one]=foo [two]=${m[one]-no} [old]=${m[old]-none}); typeset -p m',
         "typeset -A m=([old]=none [one]=foo [two]=foo)\n"),
        ('a=old; a=([x]="${a-unset}"); typeset -p a',
         "typeset -A a=([x]=unset)\n"),
        ('a=(); a=([x]="${a-unset}"); typeset -p a',
         "typeset -A a=([x]=unset)\n"),
        ('typeset -A m=([old]=old); m+=([one]=foo [two]=${m[one]-no}); typeset -p m',
         "typeset -A m=([old]=old [one]=foo [two]=foo)\n"),
        ('typeset -A foo=([key]=value1); name=foo; '
         'eval "$name=([key]=\\"\\${foo[key]} value2\\")"; echo "<${foo[key]}>"',
         "< value2>\n"),
        ('a=(); b=$a; typeset -p a b; echo "<$b>"',
         "typeset -C a=()\nb=$'(\\n)'\n<(\n)>\n"),
        ('a=(); a[2]=z; typeset -p a; echo "${!a[@]}:<${a[2]}>"',
         "typeset -a a=([2]=z)\n2:<z>\n"),
        ('a[4194303]=x; echo "${a[4194303]}"', "x\n"),
        ('typeset -a sparse; sparse[0]=x; sparse[2]=z; typeset -p sparse; '
         'typeset -A map; map[plain]=word; map["two words"]="two words"; typeset -p map',
         "typeset -a sparse=([0]=x [2]=z)\n"
         "typeset -A map=([plain]=word ['two words']='two words')\n"),
        ('a["1"]=double; a[\'2\']=single; a[3+\'4\']=math; '
         'typeset -p a; echo "${#a[@]}:${a[1]}:${a[2]}:${a[7]}"',
         "typeset -a a=([1]=double [2]=single [7]=math)\n3:double:single:math\n"),
        ('integer n=1+2; float f=1.2345678912345; nameref ref=n; '
         'typeset -p n f ref; echo "$n:$f:$ref"; whence -v integer float nameref',
         "typeset -l -i n=3\ntypeset -l -E f=1.234567891\ntypeset -n ref=n\n"
         "3:1.234567891:3\ninteger is a shell builtin\nfloat is a shell builtin\n"
         "nameref is a shell builtin\n"),
        ('a=(one two); nameref r="a[1]"; echo "${!r}:$r"; r=changed; '
         'echo "${a[1]}"; typeset -p r',
         "a[1]:two\nchanged\ntypeset -n r='a[1]'\n"),
        ("pat='[^]]'; s='ab^cd^'; echo ${s//$pat/z}", "zzzzzz\n"),
        ('[[ foo123 =~ ([a-z]+)([0-9]+) ]]; echo "${BASH_REMATCH[0]-unset}:${BASH_REMATCH[1]-unset}"',
         "unset:unset\n"),
        ('IFS=:; set -- x "y z"; at="$@"; bare=$@; star="$*"; bare_star=$*; '
         'echo "$at|$bare|$star|$bare_star"', "x y z|x y z|x:y z|x:y z\n"),
        ('typeset -E3 sci=1234; echo "$sci"; typeset -p sci',
         "1.23e+03\ntypeset -E 3 sci=1.23e+03\n"),
        ('x=foo; typeset -u x; typeset -p x; a=1+2; typeset -i a; typeset -p a; '
         'typeset -u -i both=1+2; typeset -p both; echo "$x:$a:$both"',
         "typeset -u x=FOO\ntypeset -i a=3\ntypeset -u -i both=3\nFOO:3:3\n"),
        ("alias say='print hi'; whence -v if say; whence say", "if is a keyword\nsay is an alias for 'print hi'\n'print hi'\n"),
        ('PATH=/bin; whence -v sh :; whence -vp sh', "sh is a tracked alias for /bin/sh\n: is a special shell builtin\n/bin/sh\n"),
        (r'print "line\cend" next; print stuff', "line stuff\n"),
        ('echo "$((3.5%2)) $((1.0/0)) $((0.0/0))"', "1 inf nan\n"),
        ('n=2.5; a=(one two three); echo "${a[n]}"', "three\n"),
        ('x=outer; function f { typeset x=inner; g; echo "$x"; }; function g { echo "$x"; }; f; echo "$x"',
         "outer\ninner\nouter\n"),
        ('x=outer; f() { typeset x=inner; }; f; echo "$x"', "inner\n"),
        ('typeset -i n=2+3; set -A a -- first second; echo "$n:${a[0]}:${a[1]}"', "5:first:second\n"),
        ('f() { return 4; }; f; echo "$?"', "4\n"),
        ('((n=1.25)); ((n+=.75)); echo "$n:$((n * 2.5))"', "2:5\n"),
    ],
    "zsh": SHARED_CASES + [
        (': > a; : > b; chmod +x b; print -l -- nested(/) a(.) b(*) [ab](x) missing(N) a(/N)',
         "nested\na\nb\nb\n"),
        (': > "file name"; ln -s "file name" sym; print -l -- "file name"(.) sym(@); '
         'unsetopt NOMATCH; print -r -- missing(.)', "file name\nsym\nmissing(.)\n"),
        ('a=(one two); a[1,2]=(x); echo "$a"; print -r -- "nested(/)" nested\\(\\/\\)', "x\nnested(/) nested(/)\n"),
        ('false | true | false; echo "${pipestatus[1,2]}"', "1 0\n"),
        ('a=(a "b b" c); printf "<%s>" "${(@)a[2,3]}"; echo "${(j:,:)a[2,3]}"', "<b b><c>b b,c\n"),
        ('a=(one/a.txt two/b.txt three/c.txt); printf "<%s>" "${(@)a[2,-1]:t:r}"; '
         'echo "${a[2]:t}|${a[1,2]:t}|${(j:,:)a[1,2]:t}"', "<b><c>b.txt|b.txt|b.txt\n"),
        ('s=abcd; a=(aa bb cc dd); echo "${s[1]:u}|${s[0,2]}|${a[0,2]}|${#a[1,2]}"', "A|ab|aa bb|2\n"),
        ('s=abcdef; s[2,4]=xyz; echo "$s"; s[-2,-1]+=!; echo "$s"; s[1,0]=start; echo "$s"',
         "axyzef\naxyzef!\nstartaxyzef!\n"),
        ('a=(a b c d); a[2,3]=(X Y Z); echo "$a"; a[2,4]=Q; echo "$a"; a[1,2]=(); echo "$a"',
         "a X Y Z d\na Q d\nd\n"),
        ('a=(a b c); a[2]+=(x y); echo "$a"; a[1,2]+=Z; echo "$a"; a[2]=(a b); echo "$a"',
         "a b x y c\na bZ x y c\na a b x y c\n"),
        ('a=(a b c d); i=2; a[$i,-2]=("two words"); echo "$#a:$a"; a[-1]=(); echo "$#a:$a"',
         "3:a two words d\n2:a two words\n"),
        ('a=(a b); a[4,5]=(x y); echo "$#a:$a"; a[1,0]=(first); echo "$a"',
         "5:a b  x y\nfirst a b  x y\n"),
        ('a=(a b c); i=1; a[i++,2]=(x); echo "$a:$i"; a[-4]=X; echo "$a"', "x c:2\nX x c\n"),
        ('a=(a b c); i=1; a[$i,$((i+1))]=(D); echo "$a"; a[2,2]=(N); echo "$a"', "D c\nD N\n"),
        ('setopt KSH_ARRAYS; a=(a b c); a[0,1]=(x y); echo "${a[@]}"', "x y c\n"),
        ("alias say='print hi'; whence -v if say; whence say", "if is a reserved word\nsay is an alias for print hi\nprint hi\n"),
        ('whence -v missing_cjsh_tool; echo "$?"', "missing_cjsh_tool not found\n1\n"),
        ('typeset -A a; a[foo]=bar; echo "${(k)a}:${(v)a}:$a[foo]"', "foo:bar:bar\n"),
        ('setopt pipefail; false | true; echo "$?:${pipestatus[1]}:${pipestatus[2]}"', "1:1:0\n"),
        ('x=1.25; ((x++)); echo "$x"; ((y=.75)); ((y=2)); echo "$y"', "2.25\n2.0000000000\n"),
        ('x=1.25; echo "$((x++)) $((++x)) $((x--)) $((--x))"', "1.25 3.25 3.25 1.25\n"),
        ('a=(one two); a[4]=four; echo "$#a:$a"; unset "a[1]"; echo "$#a:$a"', "4:one two  four\n4: two  four\n"),
        ('a=(one two); echo "$a[0]:$a[-3]"', ":\n"),
        ('a=(foo/a.ext dir/b.txt); echo "${a:t:r}"; printf "<%s>" ${a:t:r}', "b\n<a><b>"),
        ('x=hello; x[1]=H; echo "$x"; x[-1]=O; echo "$x"', "Hello\nHellO\n"),
        ('false | true; echo "$pipestatus[1]:$pipestatus[2]:$pipestatus"', "1:0:1 0\n"),
        (r'echo "\E"; print "\E"', "\\E\n\x1b\n"),
        ('a=(one two three); setopt KSH_ARRAYS; echo "${a[1]}|$a[1]"', "two|one[1]\n"),
        ('a=(one "two words" three); printf "<%s>" "${(@)a}" $a[2,-1]', "<one><two words><three><two words><three>"),
        ('x=abcdef; n=2; echo "${x[$n,-2]}|${x[0]}|${#x[2,4]}"', "bcde||3\n"),
        ('x=abc; echo "${x:s/b/B/:u}"; p=a///b//; echo "${p:h}|${p:t}"', "ABC\na|b\n"),
        ('echo "$((3.5&2)) $((~.5))"', "2 -1\n"),
        ('echo "$((3.5%2)) $((1.0/0)) $((0.0/0))"', "1.5 Inf NaN\n"),
        ('a=(one two three); n=2.5; echo "${a[n]}"', "two\n"),
        ('a=(one "two words"); printf "<%s>" "$a[@]"', "<one><two words>"),
        ('p=/a/b/; echo "${p:t}|${p:h}"', "b|/a\n"),
        ('n="a b"; printf "<%s>" ${=n}', "<a><b>"),
        ('a=(one two three); echo "${(j:,:)a}"; print -l -- ${(@)a}', "one,two,three\none\ntwo\nthree\n"),
        ('x=abc; echo "$x[1]:${x[-1]}"; a=(one two three); echo "$a[1,2]"', "a:c\none two\n"),
        ('x=one; echo "${x:s/o/O/}"', "One\n"),
        ('s="a b"; set -- $s; echo "$#"; set -- x${s}y; echo "$#:$1"', "1\n1:xa by\n"),
        ('a=(one "two words"); printf "<%s>" $a; echo ":${a[1]}:${a[2]}:${a[-1]}"', "<one><two words>:one:two words:two words\n"),
        ('a=(one two); a[2]=new; echo "$a[1] $a[2] $#a ${a[0]-none}"', "one new 2 none\n"),
        ('a=(one two); n=2; echo "$a[$n] ${a[$n]} $a[n-1]"', "two two one\n"),
        ('s="a b"; setopt SH_WORD_SPLIT; set -- $s; echo "$#"; unsetopt shwordsplit; set -- $s; echo "$#"', "2\n1\n"),
        ('a=(one two); setopt KSH_ARRAYS; echo "${a[0]}:${a[1]}"; unsetopt KSH_ARRAYS; echo "$a[1]"', "one:two\none\n"),
        ('p="n*"; setopt GLOB_SUBST; echo $p; unsetopt GLOB_SUBST; echo $p', "nested\nn*\n"),
        ('setopt NULL_GLOB; [[ -o nullglob ]] && echo yes; echo missing*.zz; unsetopt NULL_GLOB NOMATCH; echo missing*.zz', "yes\n\nmissing*.zz\n"),
        ('p=/a/b/File.TAR.gz; echo "${p:t}|${p:h}|${p:r}|${p:e}|${p:u}|${p:l}|${p:t:r}"',
         "File.TAR.gz|/a/b|/a/b/File.TAR|gz|/A/B/FILE.TAR.GZ|/a/b/file.tar.gz|File.TAR\n"),
        (': > a; : > b; chmod +x b; print -l -- [ab](.) *(/) [ab](*)', "a\nb\nnested\nb\n"),
        ('((n=1.25)); ((n+=.75)); echo "$n:$((n * 2.5))"', "2.0000000000:5.\n"),
    ],
}


def main():
    cjsh = str(Path(sys.argv[1]).resolve())
    dialects = {"cjsh": "cjsh", "posix": "posix", "sh": "posix", "bash": "bash",
                "dash": "dash", "ksh93": "ksh93", "zsh": "zsh"}
    failures = total = 0

    def check(name, actual, expected):
        nonlocal failures, total
        total += 1
        if actual != expected:
            failures += 1
            print(f"FAIL {name}: {actual!r}; expected {expected!r}")

    def native(name, script, stdout, status=0, flags=()):
        result = run(cjsh, ["--no-config", *flags], script)
        check(name, result[:2], (status, stdout))

    native("default dialect", "cjshopt dialect status", "cjsh\n")
    native("last dialect wins", "cjshopt dialect status", "cjsh\n", flags=("--posix", "--dialect=cjsh"))
    native("runtime switches", "cjshopt dialect posix; cjshopt dialect status; cjshopt dialect cjsh; cjshopt dialect status", "posix\ncjsh\n")
    native("invalid dialect preserves selection", "cjshopt dialect typo 2>/dev/null; cjshopt dialect status", "cjsh\n")
    native("native pipeline representation", 'false | true; printf "<%s>\\n" "${PIPESTATUS[@]}"', "<1 0>\n")
    native("quoted native array elements remain separate", 'a=(a b); printf "<%s>\\n" "${a[@]}"', "<a>\n<b>\n")
    native("native errexit preserved", 'set -e; x=$(false; echo bad); echo bad', "", 1)
    native("native aliases preserved", 'alias cjsh_probe_echo=echo\ncjsh_probe_echo yes', "yes\n")
    native("native regex stores the whole match", '[[ abc =~ b ]]; printf "%s\\n" "${BASH_REMATCH[0]-unset}"', "b\n")
    native("subshell dialect isolated", '(cjshopt dialect posix; cjshopt dialect status); cjshopt dialect status', "posix\ncjsh\n")
    native("substitution dialect isolated", 'x=$(cjshopt dialect posix; cjshopt dialect status); echo "$x"; cjshopt dialect status', "posix\ncjsh\n")
    native("posix restores extglob", 'shopt -s extglob; cjshopt dialect posix; cjshopt dialect cjsh; shopt -q extglob', "")
    native("posix startup restores environment", 'cjshopt dialect cjsh; echo "${POSIXLY_CORRECT-unset}"', "unset\n", flags=("--posix",))
    native("posix runtime restores variable", 'POSIXLY_CORRECT=original; cjshopt dialect posix; echo "$POSIXLY_CORRECT"; cjshopt dialect cjsh; echo "$POSIXLY_CORRECT"', "1\noriginal\n")
    native("child inherits restored POSIXLY_CORRECT",
           "export POSIXLY_CORRECT=original; cjshopt dialect posix; printenv POSIXLY_CORRECT; "
           "cjshopt dialect cjsh; printenv POSIXLY_CORRECT", "1\noriginal\n")
    native("posix rejects shopt listing flag", ':', "", 2, flags=("--posix", "-O"))
    native("explicit shopt persists", 'shopt -s expand_aliases; cjshopt dialect posix; cjshopt dialect cjsh; shopt -q expand_aliases', "")
    native("native autocd default", 'shopt -q autocd', "")
    native("autocd defaults follow dialect", 'shopt -q autocd; echo "$?"; cjshopt dialect posix; shopt -q autocd; echo "$?"; cjshopt dialect cjsh; shopt -q autocd', "0\n127\n")
    native("explicit autocd survives dialect changes", 'shopt -u autocd; cjshopt dialect posix; cjshopt dialect cjsh; shopt -q autocd', "", 1)
    native("posix suppresses explicit autocd", 'shopt -s autocd; cjshopt dialect posix; nested; printf "%s\\n" "$?"; cjshopt dialect cjsh; shopt -q autocd', "127\n")
    native("startup enables autocd", 'shopt -p autocd', "shopt -s autocd\n", flags=("-O", "autocd"))
    native("startup disables native autocd", 'shopt -p autocd', "shopt -u autocd\n", 1, flags=("+O", "autocd"))
    native("native interactive autocd", 'nested; printf "%s\\n" "${PWD##*/}"', "nested\n", flags=("-i",))
    native("native autocd can be disabled", 'shopt -u autocd; nested; printf "%s\\n" "$?"', "127\n", flags=("-i",))
    native("moved globstar interface", 'set -o globstar', "", 1)
    native("moved huponexit interface", 'set -o huponexit', "", 1)
    for dialect in dialects:
        flags = ("--dialect", dialect)
        native(dialect + " -e", 'false; echo bad', "", 1, (*flags, "-e"))
        native(dialect + " -C", 'echo one > artifact; echo two > artifact; cat artifact', "one\n", flags=(*flags, "-C"))
        native(dialect + " -v", 'echo yes', "yes\n", flags=(*flags, "-v"))
        native(dialect + " -h", 'echo yes', "yes\n", flags=(*flags, "-h"))
        native(dialect + " +i cancels -i", 'case $- in *i*) exit 1;; esac', "", flags=(*flags, "-i", "+i"))
    native("invocation shopt", 'shopt -q globstar', "", flags=("-O", "globstar"))
    native("command payload is data", 'printf "%s\\n" --bash', "--bash\n")
    for dialect in dialects:
        result = run(cjsh, ["--no-config", "--dialect", dialect],
                     'read -r value\ninput line\nprintf "%s\\n" "$value"\n', "stdin", ("-s",))
        check(dialect + " stdin shares read input", result[:2], (0, "input line\n"))

    native("posix dialect flag", "cjshopt dialect status", "posix\n", flags=("--dialect", "posix"))
    bash = ("--dialect", "bash")
    native("Bash dialect flag", "cjshopt dialect status", "bash\n", flags=bash)
    native("Bash dialect assignment", "cjshopt dialect status", "bash\n", flags=("--dialect=bash",))
    native("runtime Bash dialect", "cjshopt dialect bash; cjshopt dialect status", "bash\n")
    native("invalid dialect preserves Bash", "cjshopt dialect typo 2>/dev/null; cjshopt dialect status", "bash\n", flags=bash)
    native("native rejects inherit_errexit", "shopt -s inherit_errexit", "", 1)
    for option in ("checkwinsize", "promptvars"):
        native(f"native rejects {option}", f"shopt -s {option}", "", 1)
        native(f"native startup rejects {option}", ":", "", 2, ("-O", option))
        native(f"Bash enables {option}", f"shopt -q {option}", "", flags=bash)
        native(f"Bash disables {option} at startup", f"shopt -q {option}", "", 1, (*bash, "+O", option))
        native(f"preserve {option} across switches",
               f"shopt -u {option}; cjshopt dialect cjsh; cjshopt dialect bash; shopt -q {option}",
               "", 1, bash)
    native("native trap listing", "trap -p DEBUG", "trap -- - DEBUG\n")
    native("Bash unset traps", "trap -p DEBUG RETURN EXIT", "", flags=bash)
    native("Bash scalar and array snapshot", 'false | true; rc=$? pipes=("${PIPESTATUS[@]}"); '
           'echo "$rc:${pipes[*]}"', "0:1 0\n", flags=bash)
    native("Bash exported pipeline snapshot", 'true | false; export rc=$? pipes=("${PIPESTATUS[@]}"); '
           'echo "$rc:${pipes[*]}"', "1:0 1\n", flags=bash)
    native("Bash prompt status after builtin", 'false | true; cd .; echo "${PIPESTATUS[*]}"', "0\n", flags=bash)
    native("Bash prompt status after assignment", 'true | false; a=1; echo "${PIPESTATUS[*]}"', "0\n", flags=bash)
    native("Bash prompt escapes", r"""shopt -u promptvars; p='a\nb'; echo "${p@P}" """, "a\nb\n", flags=bash)
    native("Bash option condition", "[[ -o history ]] && exit 1; set -o pipefail; [[ -o pipefail ]]", "", flags=bash)
    native("Bash random values", 'n=$RANDOM; [[ -n $n && $n -ge 0 && $n -le 32767 ]]', "", flags=bash)
    native("native RANDOM stays unset", 'echo "${RANDOM-unset}"', "unset\n")

    native("Bash wins after POSIX", "cjshopt dialect status", "bash\n", flags=("--posix", *bash))
    native("POSIX wins after Bash", "cjshopt dialect status", "posix\n", flags=(*bash, "--posix"))
    for args, message in (
        (("-Z",), "invalid option: -Z"),
        (("-c",), "option requires an argument: -c"),
        (("--dialect", "nope"), "invalid dialect: nope"),
    ):
        for name, flags in (("cjsh", ("--posix",)), ("sh", ())):
            result = run(cjsh, [*flags, *args], "", "stdin", argv0=name)
            check(f"{name} {args} POSIX diagnostic", result,
                  (2, "", f"cjsh: startup: invalid argument: {message}\n"))
    for flags in ((), ("--posix", "--dialect=cjsh")):
        status, out, err = run(cjsh, [*flags, "-Z"], "", "stdin")
        check(f"{flags} native diagnostic", (status, out, "Usage: cjsh" in err), (1, "", True))

    for name in ("sh", "bash", "dash", "ksh93", "zsh"):
        result = run(cjsh, ["--no-config"], "cjshopt dialect status", argv0=name)
        check("invocation " + name, result[:2], (0, dialects[name] + "\n"))
        result = run(cjsh, ["--no-config", "--dialect=cjsh"], "cjshopt dialect status", argv0=name)
        check("override " + name, result[:2], (0, "cjsh\n"))

    result = run(cjsh, [*bash, "--login"], "cjshopt dialect sh; cjshopt dialect bash; cjshopt dialect status")
    check("only native startup, once", result[:2], (0, "native-startup\nbash\n"))
    native("Bash identity", 'echo "${BASH-unset} ${BASH_VERSION-unset} ${BASH_VERSINFO[0]-unset}"',
           "unset unset 5\n", flags=bash)
    native("Ksh declaration builtins stay gated in Bash",
           'builtin integer x=1; echo "$?:${x-unset}"', "1:unset\n", flags=bash)
    native("native -v associative lookup", "typeset -A assoc=([k]=v); key=k; "
           "test -v 'assoc[$key]'; echo test=$?; [[ -v 'assoc[$key]' ]]; echo bracket=$?",
           "test=0\nbracket=0\n")
    bash_assoc = ("--dialect", "bash")
    native("Bash -v associative lookup", "declare -A assoc=([k]=v); key=k; "
           "test -v 'assoc[$key]'; echo test=$?; [[ -v 'assoc[$key]' ]]; echo bracket=$?",
           "test=0\nbracket=0\n", flags=bash_assoc)

    ksh = ("--dialect", "ksh93")
    native("Ksh read of unbound nameref stops script",
           'typeset -n ref; echo before; echo "ref=$ref"; echo after', "before\n", 1, ksh)
    empty_nameref_array = 'typeset -n ref; echo hi; ref=(x y); echo ref=$ref'
    native("Ksh array assignment replaces an unbound nameref", empty_nameref_array,
           "hi\nref=x\n", flags=ksh)
    reference = os.environ.get("CJSH_KSH93_REFERENCE")
    if reference:
        reference_cases = (
            ("unbound nameref read", 'typeset -n ref; echo before; echo "ref=$ref"; echo after',
             (1, "before\n")),
            ("array assignment clears unbound nameref", empty_nameref_array,
             (0, "hi\nref=x\n")),
            ("associative declaration rejects indexed values",
             'typeset -A m=(one foo); echo after', (1, "")),
            ("associative append rejects indexed values",
             'typeset -A m=([old]=v); m+=(one foo); echo after', (1, "")),
            ("redirect descriptors accept one digit only",
             "echo hi 9>&1; echo hi 99>&1; echo hi 100>&1",
             (0, "hi\nhi 99\nhi 100\n")),
            ("reject nonnumeric descriptor duplication",
             "target=not-a-file-unit; echo one 1>&$target; echo status=$?",
             (0, "status=1\n")),
            ("closed self-duplication fails",
             ": 3>&3; echo after", (1, "")),
            ("closed descriptor move fails",
             ": 3>&3-; echo after", (1, "")),
            ("special builtin redirection failure stops the script",
             ": >/dev/null 2> /; echo after", (1, "")),
            ("append to both streams is unsupported",
             "echo hi &>> /dev/null", (3, "")),
            ("named descriptor closes after each command",
             "echo {myvar}>/dev/stdout; starting_fd=$myvar; "
             "echo x= {myvar}>/dev/stdout; echo $((myvar-starting_fd))",
             (0, "\nx=\n0\n")),
            ("quoted indexed subscript uses arithmetic",
             "a['foo']=bar; echo ${a['foo']}", (0, "bar\n")),
            ("spaced compound assignment",
             "a= (1 '2 3'); echo $a", (0, "1\n")),
            ("out of range assignment stops the script",
             "a[9]=x; a[-11]=E; echo after", (1, "")),
            ("out of range read stops the script",
             "a=(0 1 2 3 4); unset a[1]; unset a[4]; "
             "echo before; echo ${a[-5]}; echo after",
             (1, "before\n")),
            ("negative array slice clamps to the first element",
             'a=(v0 v1); echo "[${a[@]: -3}]"', (0, "[v0 v1]\n")),
            ("negative positional slice includes zero",
             'set -- a b; [[ ${@: -4} == "$0"* ]]; echo status=$?',
             (0, "status=0\n")),
            ("all empty array values use the null default",
             'a=("" ""); echo "${a[@]:-empty}"', (0, "empty\n")),
            ("nameref assignment to indexed target",
             "a=(X Y Z); typeset -n ref='a[0]'; ref[0]=foo; "
             "echo status=$?; echo ${a[@]}",
             (0, "status=0\nfoo Y Z\n")),
            ("nameref rejects whole-array subscript",
             "typeset -n ref='a[@]'; echo after", (1, "")),
            ("nameref rejects command substitution in subscript",
             "typeset -n ref='a[$(echo 2) + 1]'; echo after", (1, "")),
            ("Ksh rejects Bash indirect array defaults",
             '(echo "${!a[@]-default}"); echo status=$?', (0, "status=1\n")),
            ("unquoted positional splitting drops interior empties",
             'IFS=x; set -- one "" two; for i in $@; do echo -$i-; done; '
             'for i in $*; do echo -$i-; done',
             (0, "-one-\n-two-\n-one-\n-two-\n")),
            ("unquoted positional splitting keeps the last empty at",
             'set -- one two ""; for i in $@; do printf "<%s>\\n" "$i"; done',
             (0, "<one>\n<two>\n<>\n")),
            ("unquoted star drops all empty positional parameters",
             'set -- "" ""; for i in $*; do echo bad; done; echo after',
             (0, "after\n")),
            ("empty parameter subscript selects index zero",
             "a=(one two); echo ${a[]}; echo status=$?", (0, "one\nstatus=0\n")),
            ("empty assignment subscript is a syntax error",
             "a=(one two); a[]=three; echo after", (3, "")),
        )
        for label, script, expected in reference_cases:
            result = run(reference, [], script)
            check("Ksh reference " + label, result[:2], expected)
    native("Ksh accepts maximum indexed array subscript", "a[4194303]=x; echo ${a[4194303]}",
           "x\n", flags=ksh)
    native("Ksh redirect descriptors accept one digit only",
           "echo hi 9>&1; echo hi 99>&1; echo hi 100>&1",
           "hi\nhi 99\nhi 100\n", flags=ksh)
    native("Ksh rejects nonnumeric descriptor duplication",
           "target=not-a-file-unit; echo one 1>&$target; echo status=$?",
           "status=1\n", flags=ksh)
    native("Ksh rejects closed self-duplication", ": 3>&3; echo after", "", 1, ksh)
    native("Ksh rejects moving a closed descriptor", ": 3>&3-; echo after", "", 1, ksh)
    native("Ksh stops after special builtin redirection failure",
           ": >/dev/null 2> /; echo after", "", 1, ksh)
    native("Ksh rejects append to both streams", "echo hi &>> /dev/null", "", 3, ksh)
    native("Ksh closes named descriptors after each command",
           "echo {myvar}>/dev/stdout; starting_fd=$myvar; "
           "echo x= {myvar}>/dev/stdout; echo $((myvar-starting_fd))",
           "\nx=\n0\n", flags=ksh)
    native("Ksh evaluates quoted indexed subscripts as arithmetic",
           "a['foo']=bar; echo ${a['foo']}", "bar\n", flags=ksh)
    native("Ksh accepts whitespace before an array literal",
           "a= (1 '2 3'); echo $a", "1\n", flags=ksh)
    native("Ksh exits after an out of range array assignment",
           "a[9]=x; a[-11]=E; echo after", "", 1, ksh)
    native("Ksh exits after an out of range array read",
           "a=(0 1 2 3 4); unset a[1]; unset a[4]; "
           "echo before; echo ${a[-5]}; echo after",
           "before\n", 1, ksh)
    native("Ksh clamps negative array slice offsets",
           'a=(v0 v1); echo "[${a[@]: -3}]"', "[v0 v1]\n", flags=ksh)
    native("Ksh negative positional slice includes zero",
           'set -- a b; [[ ${@: -4} == "$0"* ]]; echo status=$?',
           "status=0\n", flags=ksh)
    native("Ksh uses the null default for empty array values",
           'a=("" ""); echo "${a[@]:-empty}"', "empty\n", flags=ksh)
    native("Ksh writes through an indexed nameref subscript",
           "a=(X Y Z); typeset -n ref='a[0]'; ref[0]=foo; "
           "echo status=$?; echo ${a[@]}",
           "status=0\nfoo Y Z\n", flags=ksh)
    native("Ksh rejects a whole-array nameref target",
           "typeset -n ref='a[@]'; echo after", "", 1, ksh)
    native("Ksh rejects command substitution in nameref subscript",
           "typeset -n ref='a[$(echo 2) + 1]'; echo after", "", 1, ksh)
    native("Ksh rejects Bash indirect array defaults",
           '(echo "${!a[@]-default}"); echo status=$?', "status=1\n", flags=ksh)
    native("Ksh drops interior empty positional parameters when splitting",
           'IFS=x; set -- one "" two; for i in $@; do echo -$i-; done; '
           'for i in $*; do echo -$i-; done',
           "-one-\n-two-\n-one-\n-two-\n", flags=ksh)
    native("Ksh keeps a trailing empty positional parameter for unquoted at",
           'set -- one two ""; for i in $@; do printf "<%s>\\n" "$i"; done',
           "<one>\n<two>\n<>\n", flags=ksh)
    native("Ksh drops all empty positional parameters for unquoted star",
           'set -- "" ""; for i in $*; do echo bad; done; echo after',
           "after\n", flags=ksh)
    native("Ksh empty parameter subscript selects index zero",
           "a=(one two); echo ${a[]}; echo status=$?", "one\nstatus=0\n", flags=ksh)
    native("Ksh empty assignment subscript fails at parse time",
           "a=(one two); a[]=three; echo after", "", 3, ksh)
    native("Ksh regex keeps quoted ERE metacharacters active",
           '[[ + =~ "+" ]]; echo plus=$?; [[ z =~ "." ]]; echo dot=$?',
           "plus=1\ndot=0\n", flags=ksh)
    native("Ksh malformed regex returns false", '[[ a =~ "*" ]]; echo status=$?',
           "status=1\n", flags=ksh)
    native("Ksh regex accepts bare operator characters",
           "[[ ';' =~ ; ]]; echo semi=$?; [[ '&' =~ & ]]; echo amp=$?; "
           "[[ '<>' =~ <> ]]; echo angle=$?",
           "semi=0\namp=0\nangle=0\n", flags=ksh)
    ksh_match_script = (
        'x=abc; [[ $x =~ (a)(b) ]]; printf "whole=<%s> zero=<%s> one=<%s> two=<%s> all=<%s> len=%s bash=%s\\n" '
        '"${.sh.match}" "${.sh.match[0]}" "${.sh.match[1]}" "${.sh.match[-1]}" '
        '"${.sh.match[*]}" "${#.sh.match[@]}" "${BASH_REMATCH-unset}"; '
        'printf "separate=<%s>\\n" "${.sh.match[@]}"; '
        '[[ $x =~ z ]]; echo "after=<${.sh.match[0]}>"')
    ksh_match_output = (
        "whole=<ab> zero=<ab> one=<a> two=<b> all=<ab a b> len=3 bash=unset\n"
        "separate=<ab>\nseparate=<a>\nseparate=<b>\n"
        "after=<ab>\n")
    native("Ksh regex captures live in .sh.match", ksh_match_script, ksh_match_output, flags=ksh)
    if reference:
        result = run(reference, [], ksh_match_script)
        check("Ksh reference regex captures", result[:2], (0, ksh_match_output))
    ksh_slash_script = r"""x=/_/
echo ${x////c}
echo ${x//'/'/c}
HOST_PATH=/foo/bar/baz
echo ${HOST_PATH////\\/}
echo ${HOST_PATH//'/'/\\/}
"""
    ksh_slash_output = r"""/c//c_/c//c
c_c
/\///\/f/\/o/\/o/\///\/b/\/a/\/r/\///\/b/\/a/\/z/\/
\/foo\/bar\/baz
"""
    native("Ksh parses slash delimiters in empty patterns", ksh_slash_script,
           ksh_slash_output, flags=ksh)
    if reference:
        result = run(reference, [], ksh_slash_script)
        check("Ksh reference slash delimiters", result[:2], (0, ksh_slash_output))
    native("Ksh global empty pattern matches every boundary",
           'x=-foo-; foo=; bar=; echo "${x//$foo$bar/bar}"; '
           'echo "${x/$foo$bar/bar}"; x=; echo "${x//$foo$bar/bar}"',
           "bar-barfbarobarobar-bar\nbar-foo-\nbar\n", flags=ksh)
    native("Ksh rejects indexed array subscript above maximum", "a[4194304]=x", "", 1, ksh)
    result = run(cjsh, ["--no-config", *ksh], "a=(one); a[-2]=bad; echo after")
    check("Ksh negative array index reports range failure",
          (result[0], "subscript out of range" in result[2]), (1, True))
    native("Bash defaults", "shopt -p autocd extglob expand_aliases huponexit inherit_errexit",
           "shopt -u autocd\nshopt -u extglob\nshopt -u expand_aliases\nshopt -u huponexit\nshopt -u inherit_errexit\n", 1, bash)
    native("Bash cd and dispatch", "cjshopt smart-cd status; cjshopt script-extension-interpreter status",
           "Smart cd is currently disabled.\nScript extension interpreter is currently disabled.\n", flags=bash)
    native("Bash subshell", "(cjshopt dialect status; cjshopt dialect sh; cjshopt dialect status); cjshopt dialect status",
           "bash\nposix\nbash\n", flags=bash)
    native("Bash substitution", 'v=$(cjshopt dialect status; cjshopt dialect cjsh; cjshopt dialect status); echo "$v"; cjshopt dialect status',
           "bash\ncjsh\nbash\n", flags=bash)
    native("pipeline switches", 'false | true; printf "<%s>\\n" "${PIPESTATUS[@]}"\n'
           'cjshopt dialect bash; false | true; printf "<%s>\\n" "${PIPESTATUS[@]}"\n'
           'cjshopt dialect sh; cjshopt dialect cjsh; false | true; printf "<%s>\\n" "${PIPESTATUS[@]}"',
           "<1 0>\n<1>\n<0>\n<1 0>\n")
    native("explicit options survive", "set -o pipefail; shopt -s autocd extglob expand_aliases huponexit; "
           "cjshopt dialect sh; cjshopt dialect bash; shopt -q autocd extglob expand_aliases huponexit && shopt -qo pipefail", "")
    native("explicit Bash options survive", "shopt -s inherit_errexit extglob; shopt -u expand_aliases; "
           "cjshopt dialect cjsh; cjshopt dialect posix; cjshopt dialect bash; "
           "shopt -q inherit_errexit extglob && ! shopt -q expand_aliases", "", flags=bash)
    native("deferred Bash shopt", "shopt -q inherit_errexit", "", flags=("-O", "inherit_errexit", *bash))
    native("final native rejects Bash shopt", ":", "", 2, (*bash, "-O", "inherit_errexit", "--dialect=cjsh"))
    severity = "set -o errexit_severity critical; set -e; cjshopt dialect bash; "
    native("Bash ignores native severity", severity + "false; echo bad", "", 1)
    native("native severity survives", severity + "cjshopt dialect cjsh; false; echo kept", "kept\n")
    native("Bash retains explicit dispatch", "cjshopt script-extension-interpreter status",
           "Script extension interpreter is currently enabled.\n",
           flags=("--posix", "--script-extension-interpreter", *bash))
    native("Bash restores the POSIX environment", 'export POSIXLY_CORRECT=original; cjshopt dialect sh; '
           'printenv POSIXLY_CORRECT; cjshopt dialect bash; printenv POSIXLY_CORRECT', "1\noriginal\n")
    native("Bash accepts set -o posix", "set -o posix; set +o posix; [[ a == a ]] && echo kept", "kept\n",
           flags=bash)
    for option in ("set -o invalid", "set -z", "shopt -z",
                   "set -o errexit_severity critical", "set --errexit-severity=critical"):
        native("Bash rejects " + option, option, "", 2, bash)
    for op in ("&^", "&^!"):
        native("native accepts " + op, "true " + op, "")
        native("Bash rejects " + op, "true " + op, "", 2, bash)
        native("Bash syntax check rejects " + op, "true " + op, "", 2, (*bash, "-n"))
        native("next command rejects " + op, "cjshopt dialect bash\ntrue " + op, "", 2)
        native("next command accepts " + op, "cjshopt dialect cjsh\ntrue " + op, "", flags=bash)
        native("quoted " + op, "echo '" + op + "'", op + "\n", flags=bash)

    # The recorded results also run on machines without the reference shells.
    for dialect, cases in SCRIPT_CASES.items():
        reference = os.environ.get(f"CJSH_{dialect.upper()}_REFERENCE")
        for script, output in cases:
            for source in ("command", "file", "stdin", "eval", "dot"):
                name = f"{dialect}/{source} {script}"
                expected = (0, output, "")
                if reference:
                    prefix = ["-f"] if dialect == "zsh" else []
                    check("reference " + name, run(reference, prefix, script, source), expected)
                check(name, run(cjsh, ["--no-config", "--dialect", dialect], script, source), expected)

    ksh = ("--dialect", "ksh93")
    sequential_failure = (
        "typeset -A a=([k]=old); trap 'typeset -p a' EXIT; "
        "a=([x]=hello [k]=${notfound:?missing}); echo next")
    native("ksh keeps earlier keyed values after a later expansion error",
           sequential_failure, "typeset -A a=([x]=hello)\n", 1, ksh)
    reference = os.environ.get("CJSH_KSH93_REFERENCE")
    if reference:
        result = run(reference, [], sequential_failure)
        check("ksh reference keyed assignment failure", result[:2],
              (1, "typeset -A a=([x]=hello)\n"))
    native("ksh rejects indexed values appended to an associative array",
           'typeset -A m=([old]=v); m+=(one foo); echo after', "", 1, ksh)
    native("ksh declaration rejects indexed values for an associative array",
           'typeset -A m=(one foo); echo after', "", 1, ksh)
    native("ksh stops after invalid nameref target", "ref='#'; typeset -n ref; echo after", "", 1, ksh)
    native("ksh stops after circular nameref", "typeset -n a=b; typeset -n b=a; echo after", "", 1, ksh)
    native("ksh stops after invalid declaration name", "typeset bad-name; echo after", "", 1, ksh)
    native("ksh stops script after invalid declaration name", "typeset bad-name\necho after", "", 1, ksh)
    native("ksh stops after array type conversion error",
           "typeset -a a=(x); typeset -A a; echo after", "", 1, ksh)
    native("ksh stops after invalid declaration option", "typeset -z a; echo after", "", 2, ksh)
    native("ksh stops after invalid negative presence subscript",
           "a=(one two); [[ -v a[-3] ]]; echo after", "", 1, ksh)
    native("ksh stops after invalid negative array read",
           'a=(one two); echo "${a[-3]}"; echo after', "", 1, ksh)

    dash = ("--dialect", "dash")
    for script in ("set -h", "set -o hashall", 'echo "$((1,2))"', 'echo "$((2**3))"',
                   'echo "$((n++))"', 'echo "$((2#101))"'):
        native("dash rejects " + script, script + "; echo bad", "", 2, dash)
    native("dash local syntax", 'f() { local -; set -u; }', "", flags=(*dash, "-n"))
    native("dash rejects arrays", "a=(one two)", "", 2, dash)
    native("dash local outside function", "local x; echo bad", "", 2, dash)
    native("dash and POSIX environment", 'export POSIXLY_CORRECT=old; cjshopt dialect posix\n'
           'cjshopt dialect dash\necho "$POSIXLY_CORRECT"; cjshopt dialect posix\n'
           'echo "$POSIXLY_CORRECT"; cjshopt dialect cjsh\necho "$POSIXLY_CORRECT"', "old\n1\nold\n")
    for dialect in ("dash", "ksh93", "zsh"):
        flags = ("--dialect", dialect)
        native(dialect + " POSIX return", "set -o posix; set +o posix; cjshopt dialect status",
               dialect + "\n", flags=flags)
        native(dialect + " isolation", '(cjshopt dialect bash; cjshopt dialect status); '
               'v=$(cjshopt dialect cjsh; cjshopt dialect status); echo "$v"; cjshopt dialect status',
               "bash\ncjsh\n" + dialect + "\n", flags=flags)
        native(dialect + " help as data", "echo --help", "--help\n", flags=flags)
    for dialect in ("ksh93", "zsh"):
        flags = ("--dialect", dialect)
        native(dialect + " readonly assignment", 'readonly x=ok; x=bad; echo bad\necho next', "", 1, flags)
        native(dialect + " raw print", r'print -r -- "\n" "two words"', "\\n two words\n", flags=flags)
        native(dialect + " command lookup", "whence print; whence -v print; whence missing_cjsh_tool", "print\nprint is a shell builtin\n", 1, flags)
        native(dialect + " print flags", r'print -n "a\tb"; print -r -- -n', "a\tb-n\n", flags=flags)
        native(dialect + " readonly array", 'readonly a=safe; set -A a lost 2>/dev/null; echo "$?:$a"', "1:safe\n", flags=flags)
        native(dialect + " decimal arithmetic", 'echo "$((1.5 + 2))"', "3.5\n", flags=flags)
    for dialect in ("cjsh", "bash", "posix", "dash"):
        # Some systems install an external print command.
        native(dialect + " excludes other dialect builtins",
               'PATH="$PWD/nested"; command -v print whence setopt unsetopt', "", 1, ("--dialect", dialect))
        native(dialect + " can still find an external print",
               ': > print; chmod +x print; PATH="$PWD"; test "$(command -v print)" = "$PWD/print"',
               "", flags=("--dialect", dialect))
    ksh = ("--dialect", "ksh93")
    zsh = ("--dialect", "zsh")
    native("Bash indirect expansion remains value based",
           'a=foo; foo=bar; echo "${!a}"', "bar\n", flags=bash)
    for expr in ("x++", "++x", "x--", "--x"):
        native("KornShell floating increment " + expr, 'x=1.25; echo "$((' + expr + '))"', "", 1, ksh)
    for dialect in ("ksh93", "zsh"):
        native(dialect + " nounset status", 'set -u; echo "$missing"; echo bad\necho next',
               "", 1, ("--dialect", dialect))
    for script in ("print nested(.)", "print missing*.cjsh_no_match", 'v=abc; print "${v:s/abc}"',
                   'v=abc; print "${v:Z}"', 'v=abc; print "${v:t:Z}"', 'v=abc; print "${v:t/}"'):
        native("Zsh fatal expansion " + script, script + "; echo bad\necho next", "", 1, zsh)
    for script in ("a=(a b); a[0]=x", "a=(a b); a[0,0]=(x)", "s=abc; s[1,2]=(x y)",
                   "readonly -a a=(a b); a[1,2]=(new)", "readonly -a a=(a b); a=(new)"):
        native("Zsh invalid assignment " + script, script + "; echo bad\necho next", "", 1, zsh)
    native("Zsh invalid escape option", "print -e abc", "", 1, zsh)
    native("Zsh sparse array slices", 'a=(one); a[10000002]=x; a[2,3]=(z); '
           'echo "${a[1,3]}|${a[-2,-1]}|${a[-1]:u}|${#a[1,-1]}"', "one z | x|X|10000001\n", flags=zsh)
    native("Zsh sparse array length", 'a=(one); a[10000002]=x; echo "$#a:${#a[@]}"; echo "$a"',
           "10000002:10000002\n", 1, zsh)
    native("Zsh function description", "f() { :; }; whence -v f", "f is a shell function from zsh\n", flags=zsh)
    native("Zsh missing name", "whence", "", 1, zsh)
    native("KornShell missing name", "whence", "", 2, ksh)
    native("Zsh qualifier syntax", 'print -l -- *(.) *(/) *(@)', "", flags=(*zsh, "-n"))
    native("Zsh qualifier filters", ': > a; : > .b; ln -s a sym; print -l -- *(.D) *(@) absent*(N)', ".b\na\nsym\n", flags=zsh)
    native("Zsh option isolation", 'setopt shwordsplit; (unsetopt shwordsplit); [[ -o shwordsplit ]] && echo yes', "yes\n", flags=zsh)
    native("Zsh bad option", 'setopt invalid_cjsh_option', "", 1, zsh)
    native("KornShell nested function scope", 'x=g; f() { echo "$x"; }; function h { typeset x=l; f; }; h; f', "l\ng\n", flags=ksh)
    for dialect in ("ksh93", "zsh"):
        flags = ("--dialect", dialect)
        native(dialect + " arithmetic precedence", 'x=$((2*1.5 + 3.25/2 - .5)); echo "$x"; '
               'echo "$((.5 ? 1.5 : 2.5)) $((0 && 1.0/0)) $((1 || 0.0))"', "4.125\n1.5 0 1\n", flags=flags)
        native(dialect + " arithmetic comparisons", 'echo "$((.5 < 1)) $((1.1 <= 1.1)) $((1.2 > 1)) '
               '$((2 >= 2.0)) $((3.5 != 3)) $((2.0 == 2)) $((!.5))"', "1 1 1 1 1 1 0\n", flags=flags)
        native(dialect + " invalid number", 'echo "$((1.3e+))"', "", 1, flags)
        native(dialect + " invalid print option", "print -Q", "", 1 if dialect == "zsh" else 2, flags)
        native(dialect + " invalid array name", "set -A 2bad value", "", 2, flags)
    native("Zsh literal variable glob", 's="*"; printf "<%s>" $s', "<*>", flags=zsh)
    native("Zsh glob qualifiers", ': > a; : > b; chmod +x b; print -l -- *(.) *(/) *(*)', "a\nb\nnested\nb\n", flags=zsh)
    for target, canonical in dialects.items():
        probe = 'cjshopt dialect status; echo "${POSIXLY_CORRECT-unset}"'
        if canonical not in ("posix", "dash"):
            probe += "; cjshopt smart-cd status; shopt -p autocd extglob expand_aliases huponexit; :"
        direct = run(cjsh, ["--no-config", "--dialect", target], probe)
        check(target + " direct status", direct[1].splitlines()[:2],
              [canonical, "1" if canonical == "posix" else "unset"])
        for start in dialects:
            switched = run(cjsh, ["--no-config", "--dialect", start], "cjshopt dialect " + target + "\n" + probe)
            check(start + " to " + target, switched, direct)
    for dialect in dialects:
        for shebang in ("#!/bin/bash", "#!/usr/bin/env bash", "#!/usr/bin/env -S bash -e"):
            sources = ("file", "source", "cjsh", "cjsh_compound") if dialect == "cjsh" else ("file", "source")
            for source in sources:
                result = run(cjsh, ["--no-config", "--dialect", dialect],
                             shebang + "\ncjshopt dialect status\n", source)
                expected = (dialects[dialect] + "\n") * (2 if source == "source" else 1)
                check(dialect + " " + shebang + " " + source, result[:2], (0, expected))

    # Compatibility audit regression checks across dialects (Waves 1-5).
    native("posix rejects --posix -E", ":", "", 2, ("--posix", "-E"))
    native("posix rejects --posix -o errtrace", ":", "", 2, ("--posix", "-o", "errtrace"))
    native("runtime switch to posix disables errtrace and ERR trap",
           "set -E; trap 'echo ERR_LEAK' ERR; cjshopt dialect posix\n"
           "false; echo after", "after\n")
    native("runtime switch to posix disables DEBUG and RETURN traps",
           "trap 'echo DBG_LEAK' DEBUG; trap 'echo RET_LEAK' RETURN; "
           "cjshopt dialect posix >/dev/null\n"
           "f() { :; }; echo START; f; echo ok",
           "DBG_LEAK\nDBG_LEAK\nSTART\nok\n")
    native("runtime switch to posix keeps secure mode invariant",
           "cjshopt dialect posix\ncjshopt dialect cjsh\n"
           'printf "%s\\n" "${CJSH_HISTORY_FILE-unset}"', "unset\n",
           flags=("--secure",))
    native("EXIT_CODE writable and export -p round-trips",
           'EXIT_CODE=7; eval "$(export -p)"; printf "%s\\n" "$EXIT_CODE"', "7\n",
           flags=("--posix",))
    native("posix builtins do not hijack --help",
           'false --help; echo "f=$?"; echo --help; : --help', "f=1\n--help\n",
           flags=("--posix",))
    native("help topic prints builtin usage",
           "help shopt | head -n 1", "Usage: shopt [-pqsu] [-o] [OPTNAME ...]\n")
    native("help lists commands that treat --help as data",
           'help -- : true false echo test "[[" | grep "^Usage:"',
           "Usage: :\nUsage: true\nUsage: false\nUsage: echo [-neE] [STRING ...]\n"
           "Usage: test EXPRESSION\nUsage: [[ EXPRESSION ]]\n")
    native("help describes its own arguments", "help --help | head -n 1", "Usage: help [BUILTIN ...]\n")
    native("subshell resets traps while preserving trap inspection",
           'trap "echo H" USR1; t=$(trap); case "$t" in *USR1*) echo seen;; esac; '
           '(trap "echo SUB" USR1; sh -c \'kill -USR1 $PPID\')', "seen\nSUB\n",
           flags=("--posix",))
    native("empty command preserves command substitution exit status",
           '$(exit 7); echo $?; a=$(exit 9) >/dev/null; echo $?', "7\n9\n",
           flags=("--posix",))
    native("prefix assignments chain left to right",
           'A=old; A=foo B=$A sh -c \'printf "%s:%s\\n" "$A" "$B"\'; printf "%s\\n" "$A"',
           "foo:foo\nold\n", flags=("--posix",))
    native("local without value stays unset and shadows outer",
           'x=outer; f() { local x; printf "%s|" "${x-UNSET}"; x=inner; printf "%s|" "$x"; }; '
           'f; printf "%s\\n" "$x"', "UNSET|inner|outer\n", flags=bash)
    native("declare -a preserves existing array and converts scalar",
           'a=(x y); declare -a a; s=hello; declare -a s; '
           'printf "%s:%s:%s\\n" "${a[0]}" "${a[1]}" "${s[0]}"', "x:y:hello\n", flags=bash)
    native("local arrays drop a scalar value and reject changes of type",
           'f(){ local x=foo y=bar; declare -a x; declare -A y; declare -a x; declare -A y; '
           'declare -A x; echo $?; declare -a y; echo $?; echo "${x[0]}:${y[0]}"; }; f',
           "1\n1\n:\n", flags=bash)
    native("a local nameref retains its target name after declare +n",
           'f(){ local v=one; local -n n=v; echo "${n@a}"; declare +n n; echo "$n"; }; f',
           "\nv\n", flags=bash)
    native("readonly accepts scalar and compound array values",
           'readonly -a x=one; readonly -A y="[k]=two"; readonly -A m=([k]=three); '
           'readonly -a a=(four five); echo "${x[0]}:${y[k]}:${m[k]}:${a[1]}"; declare -p y',
           'one::three:five\ndeclare -Ar y=([0]="[k]=two" )\n', flags=bash)
    native("a readonly array rejects another array value",
           'readonly -a a=(four five)\nreadonly -a a=(other)\necho $?\nexport a=(other)\necho $?\n'
           'echo "${a[0]}"', "1\n1\nfour\n", flags=bash)
    native("readonly without a value keeps the array type",
           'declare -A m; readonly -a m; declare -p m; declare -a a; readonly -A a; declare -p a',
           "declare -Ar m\ndeclare -ar a\n", flags=bash)
    native("export -n appends to a local without exporting it",
           'f(){ local V=old; export V=local; printenv V; export -n V+=new; '
           'echo "$V"; printenv V || echo absent; }; f', "local\nlocalnew\nabsent\n", flags=bash)
    native("BASH_REMATCH and read -a store bracket values literally",
           '[[ "[0]=x" =~ ^(\\[0\\]=x)$ ]]; printf "%s|" "${BASH_REMATCH[1]}"; '
           'read -a r <<< "[0]=y"; printf "%s\\n" "${r[0]}"', "[0]=x|[0]=y\n", flags=bash)
    native("DEBUG and RETURN traps preserve status and PIPESTATUS",
           "d=0; r=0; trap 'd=$((d+1)); true' DEBUG; "
           "f() { trap 'r=$((r+1)); true' RETURN; (exit 3); }; "
           'f; s=$?; printf "%s:%s\\n" "$s" "$((d>0 && r>0))"',
           "3:1\n", flags=bash)
    native("indirect prefix expansion and nameref array expansion",
           'PRE_A=1; PRE_B=2; a=(one two); declare -n ra="a[@]"; '
           'printf "<%s>" "${!PRE_@}" "$ra"; echo', "<PRE_A><PRE_B><one><two>\n", flags=bash)
    native("array transforms and anchored empty pattern replacement",
           'a=(x y); printf "<%s>" "${a[@]/#/p_}" "${a[@]/%/_s}" "${a[@]^}"; echo',
           "<p_x><p_y><x_s><y_s><X><Y>\n", flags=bash)
    native("input redirection command substitution",
           'f=$(mktemp); printf "hi\\n" >"$f"; printf "<%s>\\n" "$(< "$f")"; rm -f "$f"',
           "<hi>\n", flags=bash)
    native("export -n and += and readonly array/unset",
           'export V=a; export V+=b; printenv V; export -n V; '
           'printenv V || echo unexported; readonly RO_UNSET; '
           'printf "%s\\n" "${RO_UNSET-unset}"',
           "ab\nunexported\nunset\n", flags=bash)
    native("shopt glob and match options",
           'd=$(mktemp -d); cd "$d"; : > .h; : > Alpha; '
           'shopt -s nullglob dotglob nocaseglob nocasematch; '
           'set -- *.none; printf "%s|" "$#"; '
           'printf "%s|" alpha*; '
           '[[ ABC == +(a|b|c) ]] && echo ok; rm -rf "$d"',
           "0|Alpha|ok\n", flags=bash)
    native("array LHS subscript spaces nested brackets and single-eval compound arith",
           'a[1 + 1]=X; i=(0); a[i[0]]=Y; a[x=3]=Z; arr=(10 20); k=0; '
           'c=$(( arr[k++] += 5 )); '
           'printf "%s:%s:%s:%s:%s:%s:%s\\n" "${a[2]}" "${a[0]}" "${a[3]}" "$x" "$c" "$k" "${arr[0]}"',
           "X:Y:Z:3:15:1:15\n", flags=bash)
    native("brace expansion with quotes and before tilde",
           'HOME=/fakehome; printf "<%s>" {a,b}_"c" {\'x\',\'y\'} ~{/a,/b}; echo',
           "<a_c><b_c><x><y></fakehome/a></fakehome/b>\n", flags=bash)
    native("named FD redirection open write read close and failure rollback",
           'f=$(mktemp); exec {fd}>"$f"; echo ok >&$fd; exec {fd}>&-; '
           'exec {rfd}<"$f"; read line <&$rfd; exec {rfd}<&-; '
           'unset badfd; exec {badfd}>/nonexistent_cjsh_dir/f 2>/dev/null; '
           'printf "%s:%s:%s\\n" "$line" "$?" "${badfd-UNSET}"; rm -f "$f"',
           "ok:1:UNSET\n", flags=bash)
    native("command -p with readonly PATH and set +h",
           'PATH=/nonexistent; readonly PATH; command -p ls /dev/null >/dev/null && echo ok',
           "ok\n", flags=("--posix",))
    native("LC_ALL=C counts bytes in parameter length",
           'LC_ALL=C; s=$(printf "\\303\\251"); printf "%s\\n" "${#s}"',
           "2\n", flags=("--posix",))
    native("set +o prints reusable options and set -o vi/emacs toggles",
           'set -o vi; set -o emacs; set +o | grep -q "^set -o emacs$" && echo ok',
           "ok\n", flags=("--posix",))
    native("unset HOME is not synthesized into environment",
           'env -u HOME "$0" --no-config --posix -c \'printf "%s\\n" "${HOME-UNSET}"\'',
           "UNSET\n", flags=("--posix",))
    native("bash mode dash-c sets c flag in dollar-minus",
           'case $- in *c*) echo has_c;; esac',
           "has_c\n", flags=bash)
    native("bash mode readonly assignment aborts semicolon list but not next line",
           'readonly R=1; R=2; echo bad\necho next',
           "next\n", flags=bash)
    native("bash mode failglob aborts semicolon list",
           'shopt -s failglob; echo *.cjsh_no_such_match 2>/dev/null; echo bad',
           "", status=1, flags=bash)
    native("bash mode caller builtin reports stack frame",
           'inner() { caller 0; }; outer() { inner; }; outer | grep -q "outer" && echo ok',
           "ok\n", flags=bash)

    print(f"CJSH_TEST_COUNTS passed={total - failures} failed={failures} skipped=0")
    return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
