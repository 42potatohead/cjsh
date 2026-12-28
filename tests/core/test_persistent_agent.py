#!/usr/bin/env python3

# test_persistent_agent.py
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

from __future__ import annotations

from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import re
import select
import shlex
import signal
import struct
import sys
import tempfile
import termios
import time

from pty_support import cjsh_binary_argument, normalize_terminal_output
from test_agent_mode_interactive import (
    COMMAND_OUTPUT_END,
    PROMPT_INPUT_START,
    Session,
    assert_waiting_shimmer,
)


def send(**message):
    print(json.dumps(message, ensure_ascii=False), flush=True)


def serve():
    """The test controls progress through a FIFO while cjsh owns the terminal."""
    if Path("reserved").exists():
        try:
            descriptor = os.fstat(8)
        except OSError:
            pass
        else:
            assert not os.path.samestat(descriptor, os.stat("reserved"))
    Path("server.pid").write_text(str(os.getpid()))
    gate = os.open("gate", os.O_RDWR)
    thread = "fixture-thread"
    turn = 0
    pending = b""
    while True:
        ready, _, _ = select.select([gate, 0], [], [], 20)
        if not ready:
            raise TimeoutError("The test did not release the server.")
        context = dict(threadId=thread, turnId=str(turn), itemId="reply")
        if gate in ready:
            action = os.read(gate, 1)
            if action == b"u":
                send(method="item/agentMessage/delta",
                     params=dict(context, delta="first line\nsecond line\n"))
            elif action in (b"f", b"i"):
                status = "completed" if action == b"f" else "interrupted"
                send(method="turn/completed",
                     params=dict(threadId=thread, turn=dict(id=str(turn), status=status)))
            elif action == b"a":
                send(id="r1", method="item/commandExecution/requestApproval",
                     params=dict(context, command="printf safe", cwd=os.getcwd(), reason="fixture",
                                 networkApprovalContext=dict(host="example.invalid", protocol="https"),
                                 environmentId="remote-fixture"))
                send(id=73, method="item/permissions/requestApproval",
                     params=dict(context, permissions=dict(network=dict(enabled=True)), cwd=os.getcwd()))
            elif action == b"p":
                send(method="item/started", params=dict(context, item=dict(
                    id="patch", type="fileChange", changes=[dict(path="sample.txt", diff="+approved")])))
                send(id=74, method="item/fileChange/requestApproval",
                     params=dict(context, itemId="patch", reason="Edit sample.txt"))
            elif action == b"q":
                send(id=75, method="item/tool/requestUserInput", params=dict(context, questions=[
                    dict(id="color", header="Color", question="Which color?", options=[
                        dict(label="Blue", description="Ocean"),
                        dict(label="Green", description="Grass")])]))
            elif action == b"c":
                send(method="item/fileChange/patchUpdated", params=dict(
                    context, itemId="patch", changes=[dict(path="other.txt", diff="+changed")]))
            elif action == b"v":
                for method, fields in [
                    ("execCommandApproval", {}),
                    ("applyPatchApproval", {}),
                    ("item/tool/call", {}),
                    ("mcpServer/elicitation/request", {}),
                    ("item/tool/requestUserInput", dict(questions=[dict(
                        id="secret", question="Secret?", isSecret=True, options=[dict(label="yes")])])),
                    ("item/fileChange/requestApproval", dict(grantRoot="/")),
                    ("item/commandExecution/requestApproval", dict(kind="writeStdin", command="yes")),
                    ("item/permissions/requestApproval", dict(permissions=dict(unknown=True))),
                ]:
                    send(method=method, id=method, params=dict(context, **fields))
            elif action == b"r":
                # JSON strings with different escapes can identify the same request.
                print(r'{"method":"serverRequest/resolved","params":{"threadId":"fixture-thread","requestId":"r\u0031"}}', flush=True)
                # The next response proves that cjsh processed the resolution.
                send(method="fixture/sync", id="sync", params={})
            elif action == b"l":
                send(id="late", method="item/commandExecution/requestApproval",
                     params=dict(context, command="printf late", cwd=os.getcwd()))
            elif action == b"M":
                send(method="item/started", params=dict(context, item=dict(
                    id="cmd", type="commandExecution", command="printf demo")))
                send(method="thread/tokenUsage/updated", params=dict(
                    context, tokenUsage=dict(total=dict(totalTokens=12345))))
                send(method="thread/tokenUsage/updated", params=dict(
                    context, turnId="old", tokenUsage=dict(total=dict(totalTokens=99999))))
            elif action == b"P":
                send(method="item/completed", params=dict(context, item=dict(
                    id="cmd", type="commandExecution", exitCode=0)))
                send(method="thread/settings/updated", params=dict(
                    threadId=thread, threadSettings=dict(model="tiny", effort="high")))
                send(method="thread/settings/updated", params=dict(
                    threadId="other", threadSettings=dict(model="foreign", effort="wrong")))
                send(method="model/rerouted", params=dict(context, fromModel="tiny", toModel="small"))
                send(method="account/rateLimits/updated", params=dict(rateLimits=dict(
                    primary=dict(usedPercent=100, windowDurationMins=300))))
                send(method="turn/plan/updated", params=dict(context, plan=[
                    dict(step="Ignore this step", status="completed"),
                    dict(step="Check [red]files[/]", status="inProgress")]))
            elif action == b"E":
                send(method="thread/settings/updated", params=dict(
                    threadId=thread, threadSettings=dict(model="auto", effort=None)))
            elif action == b"o":
                send(method="item/agentMessage/delta", params=dict(context, delta="visible update\n"))
                send(method="fixture/sync", id="sync", params={})
            elif action == b"s":
                delta = dict(method="item/agentMessage/delta",
                             params=dict(context, itemId="split", delta="π🙂 "))
                frame = json.dumps(delta, ensure_ascii=False).encode() + b"\n"
                for b in frame:
                    os.write(1, bytes([b]))
                send(method="item/agentMessage/delta",
                     params=dict(context, itemId="split", delta="partial-visible"))
            elif action == b"e":
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="split", text="π🙂 partial-visible and final")))
                send(method="item/started", params=dict(context, item=dict(
                    type="commandExecution", id="cmd", command="printf check")))
                send(method="item/commandExecution/outputDelta",
                     params=dict(context, itemId="cmd", delta="output once\ntrailing"))
                send(method="item/completed", params=dict(context, item=dict(
                    type="commandExecution", id="cmd",
                    aggregatedOutput="output once\ntrailing line\n", exitCode=4)))
                for method in ("item/started", "item/completed"):
                    send(method=method, params=dict(context, item=dict(
                        type="webSearch", id="search", query="fixture docs")))
                send(method="item/completed", params=dict(context, item=dict(
                    type="commandExecution", id="read", command="cat notes.txt", exitCode=0,
                    commandActions=[dict(type="read", name="notes.txt", path="notes.txt")],
                    aggregatedOutput="raw file contents")))
                for method, status in (("item/started", "inProgress"), ("item/completed", "completed")):
                    send(method=method, params=dict(context, item=dict(
                        type="mcpToolCall", id="tool", tool="list_files", status=status)))
                send(method="item/completed", params=dict(context, item=dict(
                    type="fileChange", id="patch", changes=[dict(
                        path="report.txt", diff="-old record\n+new record\n")])))
                send(method="item/agentMessage/delta", params=dict(context,
                     delta="\x1b[2Ksafe\x1b]52;c;hidden-data\x07\x9b2K text\n"))
                send(method="item/agentMessage/delta", params=dict(context, delta="done streaming\n"))
            elif action == b"C":
                for item in [
                    dict(type="commandExecution", id="one", status="failed", exitCode=5,
                         command="python3 - <<'PY'\nprint('private script')\nPY"),
                    dict(type="commandExecution", id="two", status="declined", command="touch x"),
                    dict(type="commandExecution", id="three", status="completed", exitCode=0,
                         commandActions=[dict(type="listFiles", path="src")]),
                    dict(type="commandExecution", id="four", status="completed", exitCode=0,
                         commandActions=[dict(type="search", query="needle")]),
                    dict(type="collabAgentToolCall", id="five", tool="review", status="interrupted"),
                    dict(type="dynamicToolCall", id="six", tool="test\x1b]52;c;secret\x07", success=False),
                    dict(type="fileChange", id="seven", status="completed", changes=[
                        dict(path="a.txt", kind=dict(type="add"), diff="+private edit"),
                        dict(path="b.txt", kind=dict(type="add"), diff="+another edit")]),
                ]:
                    send(method="item/completed", params=dict(context, item=item))
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="summary", text="Finished tools")))
            elif action == b"t":
                for _ in range(1024):
                    send(method="item/agentMessage/delta",
                         params=dict(context, itemId="long", delta="unbroken" * 64))
                send(method="turn/completed",
                     params=dict(threadId=thread, turn=dict(id=str(turn), status="completed")))
                Path("long-done").touch()
            elif action == b"w":
                send(method="item/agentMessage/delta", params=dict(
                    context, itemId="corrected", delta="preliminary"))
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="corrected", text="revised answer")))
                send(method="item/agentMessage/delta", params=dict(
                    context, itemId="multiline", delta="first version kept\nold tail"))
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="multiline", text="first version kept\nnew tail")))
                send(method="item/agentMessage/delta", params=dict(
                    context, itemId="update", delta="earlier line\npartial"))
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="update", text="corrected line\nfinal text")))
                send(method="item/completed", params=dict(context, item=dict(
                    type="agentMessage", id="whole", text="begin-" + "猫" * 7000 + "-end")))
                send(method="turn/completed", params=dict(
                    threadId=thread, turn=dict(id=str(turn), status="completed")))
            elif action == b"b":
                sys.stderr.buffer.write(b"private-diagnostic\n" * 100000)
                sys.stderr.buffer.flush()
                for _ in range(8):
                    send(method="item/agentMessage/delta",
                         params=dict(context, delta=("x" * 100 + "\n") * 4000))
                send(id="limit", method="item/commandExecution/requestApproval",
                     params=dict(context, command="printf after-load", cwd=os.getcwd()))
                Path("flooded").touch()
            elif action == b"x":
                return
            elif action == b"k":
                # A helper can keep the protocol pipes open after the server exits.
                holder = os.open("holder", os.O_WRONLY)
                child = os.fork()
                if child == 0:
                    signal.alarm(15)
                    signal.pause()
                    os._exit(0)
                os.write(holder, str(child).encode())
                return
            elif action == b"m":
                os.write(1, b'{"method":"bad",}\n')
            elif action == b"z":
                sys.stdout.buffer.write(b"z" * (5 * 1024 * 1024))
                sys.stdout.buffer.flush()
            elif action == b"h":
                signal.signal(signal.SIGTERM, signal.SIG_IGN)
                Path("stalled").touch()
                signal.pause()
            elif action == b"d":
                send(method="item/agentMessage/delta",
                     params=dict(context, delta="before command returns\n"))
                sys.stderr.buffer.write(b"diagnostic-canary" * 20000)
                sys.stderr.buffer.flush()
                Path("drained").touch()
            elif action == b"j":
                send(method="item/agentMessage/delta",
                     params=dict(context, delta="after menu\n"))
                Path("menu-sent").touch()
        if 0 not in ready:
            continue
        block = os.read(0, 65536)
        if not block:
            Path("eof").touch()
            return
        pending += block
        while b"\n" in pending:
            line, pending = pending.split(b"\n", 1)
            request = json.loads(line)
            if request.get("id") == "sync":
                assert request["error"]["code"] == -32601
                Path("resolved").touch()
                continue
            with open("requests", "a", encoding="utf-8") as log:
                print(line.decode(), file=log)
            method = request.get("method")
            params = request.get("params", {})
            if method == "initialize":
                if not Path("hold-start").exists():
                    send(id=request["id"], result=dict(userAgent="fixture"))
            elif method == "account/rateLimits/read":
                if Path("limits").exists():
                    send(id=request["id"], result=dict(rateLimits=dict(
                        primary=dict(usedPercent=25, windowDurationMins=300),
                        secondary=dict(usedPercent=8, windowDurationMins=10080))))
                else:
                    send(id=request["id"], error=dict(code=-32601, message="No account limits"))
            elif method == "thread/read":
                cwd = os.getcwd() if params["threadId"] == thread else "/"
                send(id=request["id"], result=dict(thread=dict(id=params["threadId"], cwd=cwd)))
            elif method == "thread/resume":
                assert params["threadId"] == thread and "cwd" not in params
                send(id=request["id"], result=dict(thread=dict(id=thread, cwd=os.getcwd()),
                                                   model="auto", reasoningEffort="medium"))
            elif method == "thread/start":
                assert os.path.samefile(params["cwd"], ".")
                model = "other" if Path("wrong-model").exists() else params.get("model", "auto")
                send(id=request["id"], result=dict(thread=dict(id=thread, cwd=os.getcwd()), model=model,
                                                   reasoningEffort="low" if model == "tiny" else None))
            elif method == "turn/start":
                assert params["threadId"] == thread
                turn += 1
                info = dict(id=str(turn), status="inProgress")
                send(id=request["id"], result=dict(turn=info))
                send(method="turn/started", params=dict(threadId=thread, turn=info))
                send(method="item/agentMessage/delta",
                     params=dict(threadId=thread, turnId=str(turn), itemId="reply",
                                 delta=f"received turn {turn}\n"))

            elif method == "turn/steer":
                assert params["expectedTurnId"] == str(turn)
                assert params["threadId"] == thread
                text = params["input"][0]["text"]
                if text == "reject me":
                    send(id=request["id"], error=dict(code=-32000, message="cannot steer"))
                elif text == "too late":
                    send(method="turn/completed", params=dict(
                        threadId=thread, turn=dict(id=str(turn), status="completed")))
                    send(id=request["id"], result=dict(turnId=str(turn)))
                else:
                    send(id=request["id"], result=dict(turnId=str(turn)))
                    send(method="item/agentMessage/delta", params=dict(context, delta="steered\n"))
            elif method == "turn/interrupt":
                assert params == dict(threadId=thread, turnId=str(turn))
                if turn == 2:
                    send(id=request["id"], error=dict(code=-32000, message="Still running"))
                    continue
                send(id=request["id"], result={})
                send(method="item/agentMessage/delta", params=dict(context, delta="interrupt ack\n"))
            elif method is None:
                send(method="item/agentMessage/delta",
                     params=dict(context, delta=f"reply to {request['id']}\n"))


def acp_server():
    Path("server.pid").write_text(str(os.getpid()))
    gate = os.open("gate", os.O_RDWR)
    pending = b""
    session = "acp-fixture"
    running = None

    def result(request, **values):
        send(jsonrpc="2.0", id=request["id"], result=values)

    def update(event, **fields):
        send(jsonrpc="2.0", method="session/update",
             params=dict(sessionId=session, update=dict(sessionUpdate=event, **fields)))

    def chunk(text):
        update("agent_message_chunk", content=dict(type="text", text=text + "\n"))

    while True:
        ready, _, _ = select.select([gate, 0], [], [], 20)
        if not ready:
            raise TimeoutError("The test did not release the ACP server.")
        if gate in ready:
            action = os.read(gate, 1)
            if action == b"f":
                result(running, stopReason="end_turn")
                running = None
            if action == b"a":
                send(jsonrpc="2.0", method="session/request_permission", id="perm:1",
                     params=dict(sessionId=session, toolCall=dict(
                         toolCallId="edit1", title="test edit", kind="edit", rawInput={"file":"sample.txt"}),
                         options=[dict(optionId="wide", kind="allow_always", name="Always"),
                                  dict(optionId="once", kind="allow_once", name="Allow"),
                                  dict(optionId="no", kind="reject_once", name="Deny")]))
            if action == b"T":
                update("agent_thought_chunk", content=dict(type="text", text="private thought"))
            if action == b"M":
                update("config_option_update", configOptions=[
                    dict(category="model", id="model", type="select", currentValue="fast"),
                    dict(category="thought_level", id="depth", type="select", currentValue="high")])
                update("usage_update", used=400, size=8000, cost=dict(amount=0.012, currency="USD"))
                update("tool_call", toolCallId="list", kind="read", title="Inspect files",
                       status="in_progress")
            if action == b"R":
                update("tool_call", toolCallId="one", title="read", kind="read", status="pending")
                update("tool_call_update", toolCallId="one", status="in_progress",
                       locations=[dict(path=os.path.join(os.getcwd(), "notes.txt"))])
                update("tool_call", toolCallId="two", title="compile", status="pending")
                update("tool_call_update", toolCallId="one", status="completed",
                       content=[dict(type="content", content=dict(type="text", text="private file"))])
                update("tool_call_update", toolCallId="two", status="failed")
                chunk("Finished checks")
            if action == b"P":
                update("tool_call_update", toolCallId="list", status="completed")
                update("config_option_update", configOptions=[
                    dict(category="model", id="model", type="select", currentValue="fast")])
                update("plan", entries=[dict(content="Check the report", status="in_progress")])
            if action == b"d":
                update("tool_call", toolCallId="edit1", title="Update sample", kind="edit",
                       status="pending")
                update("tool_call_update", toolCallId="edit1", status="in_progress")
                update("tool_call_update", toolCallId="edit1", status="completed", content=[
                    dict(type="content", content=dict(type="text", text="edit succeeded")),
                    dict(type="diff", path="sample.txt", oldText="before", newText="after")])
                chunk("After the edit")
                chunk("Next step\n\n    Keep this indent")
        if 0 not in ready:
            continue
        data = os.read(0, 65536)
        if not data:
            Path("eof").touch()
            return
        pending += data
        while b"\n" in pending:
            raw, pending = pending.split(b"\n", 1)
            request = json.loads(raw)
            with open("requests", "a", encoding="utf-8") as log:
                print(raw.decode(), file=log)
            assert request["jsonrpc"] == "2.0"
            params = request.get("params", {})
            method = request.get("method")
            if method == "initialize":
                assert params["protocolVersion"] == 1
                assert params["clientCapabilities"] == {}
                caps = {} if Path("no-list").exists() else {"list": {}}
                if not Path("load-only").exists():
                    caps["resume"] = {}
                result(request, protocolVersion=1, agentCapabilities=dict(
                    loadSession=True, sessionCapabilities=caps))
            elif method == "session/list":
                if "cursor" not in params:
                    result(request, sessions=[], nextCursor="page2")
                else:
                    assert params["cursor"] == "page2"
                    cwd = "/" if Path("wrong-cwd").exists() else os.getcwd()
                    result(request, sessions=[dict(sessionId=session, cwd=cwd)])
            elif method in ("session/new", "session/resume", "session/load"):
                assert os.path.samefile(params["cwd"], ".") and params["mcpServers"] == []
                if method != "session/new":
                    assert params["sessionId"] == session
                if Path("no-login").exists():
                    send(jsonrpc="2.0", id=request["id"],
                         error=dict(code=-32000, message="Login required"))
                    continue
                if method == "session/load":
                    chunk("old transcript")
                result(request, sessionId="different" if Path("wrong-id").exists() else session,
                       configOptions=[dict(id="effort", type="select", currentValue="default")],
                       models=dict(currentModelId="auto", availableModels=[dict(modelId="small")]))
                update("available_commands_update", availableCommands=[
                    dict(name="review", description="Review a file"),
                    dict(name="test", description="Run a test")])
            elif method == "session/set_model":
                assert params == dict(sessionId=session, modelId="small")
                result(request)
            elif method == "session/prompt":
                assert params["sessionId"] == session
                query = params["prompt"][0]["text"]
                if running:
                    if query == "reject me":
                        send(jsonrpc="2.0", id=request["id"], error=dict(code=-32603, message="Busy"))
                        continue
                    assert query == "steer it"
                    if Path("replace-prompt").exists():
                        result(running, stopReason="end_turn")
                        running = request
                    else:
                        result(request, stopReason="end_turn")
                    chunk("ACP steered")
                elif query == "no updates":
                    result(request, stopReason="max_tokens")
                elif query == "expired":
                    send(jsonrpc="2.0", id=request["id"], error=dict(code=-32000, message="Expired"))
                else:
                    running = request
                    chunk("ACP got " + query)
            elif method == "session/cancel":
                assert "id" not in request and params["sessionId"] == session
                result(running, stopReason="cancelled")
                running = None
            elif method is None:
                chunk("permission reply")


def complete_turn(shell, gate):
    start = len(shell.output)
    gate.write(b"f")
    # The idle prompt shows the model directly below the input.
    shell.wait_for_normalized(b"cjsh> \nModel ", start=start)
    assert b"Turn completed" not in shell.output[start:]


def check_acp(binary, root):
    for app in ("opencode", "agy"):
        case = root / app
        case.mkdir()
        options = "--resume acp-fixture" if app == "agy" else ""
        with fixture(binary, case, protocol="acp", name=app,
                     steer=app == "agy", options=options) as (shell, gate):
            shell.enter_text(b"@@ first")
            shell.wait_for_normalized(b"ACP got first")
            shell.run_command(b"printf ok > shell")
            assert (case / "shell").read_text() == "ok"
            if app == "opencode":
                shell.enter_text(b"printf retained > draft", SEND)
                shell.wait_for_normalized(b"busy")
                start = len(shell.output)
                shell.write(b"\r")
                shell.wait_for_next_prompt(start)
                assert (case / "draft").read_text() == "retained"
            else:
                shell.enter_text(b"steer it", SEND)
                shell.wait_for_normalized(b"ACP steered")
            gate.write(b"a")
            shell.wait_for_normalized(b"test edit")
            shell.write(REVIEW + DOWN * 2 + b"\r")
            shell.wait_for_normalized(b"to confirm")
            shell.write(REVIEW)
            shell.wait_for_normalized(b"permission reply")
            assert responses(case)["perm:1"] == {
                "outcome": {"outcome": "selected", "optionId": "once"}}
            start = len(shell.output)
            gate.write(b"d")
            shell.wait_for_normalized(b"Keep this indent", start=start)
            text = normalize_terminal_output(bytes(shell.output[start:]))
            assert text.count("• Edited sample.txt\n".encode()) == 1, text[-420:]
            assert re.search(rb"\d\d:\d\d:\d\d  After the edit\n", text), text[-420:]
            assert b"          Next step\n\n              Keep this indent\n" in text
            for noise in (b"edit1", b"edit succeeded", b"+after", b"-before", b"in_progress"):
                assert noise not in text, noise
            complete_turn(shell, gate)
            shell.run_command(b"cjshopt agent-mode status > status")
            status = (case / "status").read_text()
            assert "idle in" in status and " /review /test" in status, status
            shell.enter_text(b"second", SEND)
            shell.wait_for_normalized(b"ACP got second")
            shell.run_command(b"cjshopt agent-mode interrupt")
            shell.wait_for_normalized(b"Turn interrupted")
            sent = [r.get("method") for r in requests(case)]
            assert sent.count("session/prompt") == (3 if app == "agy" else 2), sent
            assert sent.count("session/resume" if app == "agy" else "session/new") == 1
            shell.run_command(b"history -w saved")
            history = (case / "saved").read_text().splitlines()
            assert history.count("@@ first") == 1 and history.count("@@ second") == 1
            assert ("@@ steer it" in history) == (app == "agy")
            assert "@@ printf retained > draft" not in history


def check_acp_without_updates(binary, root):
    with fixture(binary, root, protocol="acp", steer=False) as (shell, _):
        shell.enter_text(b"@@ no updates")
        shell.wait_for_normalized(b"Stop reason max_tokens")
        shell.enter_text(b"@@ expired")
        shell.wait_for_normalized(b"Sign in to the harness before you send")
        shell.run_command(b"history -w saved")
        history = (root / "saved").read_text().splitlines()
        assert history.count("@@ no updates") == 1 and "@@ expired" not in history
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"@@ expired", start=start)
        shell.write(b"\x15")


def check_steering_order(binary, root):
    # Antigravity can acknowledge the original prompt before the steering prompt.
    (root / "replace-prompt").touch()
    with fixture(binary, root, protocol="acp", name="custom", steer=True) as (shell, gate):
        shell.enter_text(b"@@ first")
        shell.wait_for_normalized(b"ACP got first")
        shell.enter_text(b"reject me", SEND)
        shell.wait_for_normalized(b"rejected the steering message")
        shell.enter_text(b"still here", SEND)
        shell.wait_for_normalized(b"Review the unsent message")
        shell.write(b"\x15")
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"@@ reject me", start=start)
        shell.write(b"\x15")
        shell.enter_text(b"steer it", SEND)
        shell.wait_for_normalized(b"ACP steered")
        shell.run_command(b"cjshopt agent-mode status > state")
        assert "running in" in (root / "state").read_text()
        shell.run_command(b"cjshopt agent-mode interrupt")
        shell.wait_for_normalized(b"Turn interrupted.")
        assert requests(root)[-1]["method"] == "session/cancel"
        shell.run_command(b"history -w saved")
        history = (root / "saved").read_text().splitlines()
        assert history.count("@@ first") == 1 and history.count("@@ steer it") == 1
        assert "@@ reject me" not in history and "@@ still here" not in history
        assert [r["params"]["prompt"][0]["text"] for r in requests(root)
                if r.get("method") == "session/prompt"] == ["first", "reject me", "steer it"]


def check_session_options(binary, root):
    errors = {
        "wrong-cwd": b"did not list this session",
        "wrong-id": b"different session or directory",
        "no-list": b"cannot verify and resume",
        "no-login": b"Sign in to the harness",
        "unavailable": b"did not offer the requested model",
        "wrong-model": b"did not select the requested model",
    }
    for scenario in ("load-only", "codex", *errors):
        case = root / scenario
        case.mkdir()
        (case / scenario).touch()
        app = "codex" if scenario in ("codex", "wrong-model") else "acp"
        options = "--model missing" if scenario == "unavailable" else "--model small"
        if app == "acp":
            options += " --resume acp-fixture"
        # A familiar name must not select a protocol or enable steering.
        with fixture(binary, case, protocol=app, name="codex", steer=False,
                     options=options) as (shell, gate):
            shell.run_command(b"cjshopt agent-mode status")
            shell.wait_for_normalized(b"Protocol: " + app.encode())
            shell.wait_for_normalized(b"Steering: off")
            shell.wait_for_normalized(b"Requested model " + options.split()[1].encode())
            if app == "acp":
                shell.wait_for_normalized(b"Resume acp-fixture")
            assert not (case / "server.pid").exists()
            shell.enter_text(b"@@ literal message")
            if scenario in errors:
                shell.wait_for_normalized(errors[scenario])
                shell.wait_for_normalized(b"Session lost")
                assert "literal message" not in (case / "requests").read_text()
                if scenario == "no-list":
                    assert [r["method"] for r in requests(case)] == ["initialize"]
                start = len(shell.output)
                shell.write(REVIEW)
                shell.wait_for_normalized(b"@@ literal message", start=start)
                shell.write(b"\x15")
                continue
            if app == "codex":
                shell.wait_for_normalized(b"received turn 1")
                assert requests(case)[-3]["params"]["model"] == "small"
                shell.enter_text(b"@@ keep this")
                shell.wait_for_normalized(b"busy")
                shell.write(b"\x15")
                assert requests(case)[-1]["method"] == "turn/start"
            else:
                shell.wait_for_normalized(b"  ACP got literal message")
                assert [r["method"] for r in requests(case)][-3:] == [
                    "session/load", "session/set_model", "session/prompt"]
                assert b"old transcript" not in shell.output
                shell.enter_text(b"@@ preserve me")
                shell.wait_for_normalized(b"busy")
                shell.write(b"\x15")
            assert usage_fields(shell, case) == "Model small"


def requests(root):
    return [json.loads(line) for line in (root / "requests").read_text().splitlines()]


def responses(root):
    return {r["id"]: r.get("result") for r in requests(root) if "method" not in r}


def wait_for_exit(shell):
    # Keep reading the final redraws and answer terminal queries until the shell exits.
    deadline = time.monotonic() + 5
    while shell.process.poll() is None:
        assert time.monotonic() < deadline, "The shell did not exit."
        shell.pump()
    return shell.process.returncode


@contextmanager
def fixture(binary, root, *, flags=(), config="", options="", name="codex", protocol="codex",
            steer=True, controls="--trigger-prefix '@@' --key alt-g --review-key alt-v", color=False):
    os.mkfifo(root / "gate")
    command = shlex.join([sys.executable, str(Path(__file__).resolve()),
                          "--server" if protocol == "codex" else "--acp"])
    (root / ".cjshrc").write_text(
        config + f"cjshopt agent-mode session {name} --protocol {protocol} "
        f"--command {shlex.quote(command)} {controls} {'--steer' if steer else ''} {options}\n"
    )
    shell = Session(binary, str(root), cwd=str(root), no_color=not color, shell_args=flags)
    try:
        shell.wait_for(PROMPT_INPUT_START)
        assert not (root / "server.pid").exists()
        with open(root / "gate", "r+b", buffering=0) as gate:
            yield shell, gate
        if shell.process.poll() is None:
            shell.enter_text(b"exit --force 0")
            assert wait_for_exit(shell) == 0
    finally:
        clean_exit = shell.process.poll() is not None
        shell.close()
        if (root / "server.pid").exists():
            pid = int((root / "server.pid").read_text())
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                pass
            else:
                os.kill(pid, signal.SIGKILL)
                if clean_exit:
                    raise AssertionError("The server survived shell exit.")


def usage_fields(shell, root):
    shell.run_command(b"cjshopt agent-mode status > stats")
    # The directory and program can contain words that also occur in the usage fields.
    stats = (root / "stats").read_text()
    return stats.partition("  Pending 0  ")[2].partition("\n")[0].partition(" /")[0]


def check_live_status(binary, root):
    root = root / "7d"
    root.mkdir()
    (root / "limits").touch()
    with fixture(binary, root, name="work", options="--model tiny", color=True) as (shell, gate):
        shell.enter_text(b"@@ observe")
        shell.wait_for_normalized(b"received turn 1")
        start = len(shell.output)
        gate.write(b"M")
        shell.wait_for_normalized(b"Running [1s]: printf demo", start=start)
        output = bytes(shell.output[start:])
        assert_waiting_shimmer(output, b"printf demo")
        text = normalize_terminal_output(output)
        assert "Model tiny · Effort low · Tokens 12345".encode() in text, text[-350:]
        assert b"Quota 5h 75% left" in text and b"7d 92% left" in text
        assert b"99999" not in text
        shell.paste(b"printf intact > draft")
        start = len(shell.output)
        for width, label in [(48, "tiny · low · 12345 tok · 5h 75%, 7d 92% left"),
                             (24, "tiny · low · 12345 ..."),
                             (95, "Model tiny · Effort low · Tokens 12345 · Quota 5h 75% left, 7d 92% left")]:
            fcntl.ioctl(shell.master_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, width, 0, 0))
            os.kill(shell.process.pid, signal.SIGWINCH)
            shell.wait_for_normalized(label.encode(), start=start)
            start = len(shell.output)
        gate.write(b"P")
        shell.wait_for_normalized(b"Check [red]files[/]", start=start)
        shell.wait_for_normalized(b"Quota 5h 0% left", start=start)
        shell.wait_for_normalized("Model small · Effort high".encode(), start=start)
        shell.wait_for_normalized("• Ran printf demo\n".encode(), start=start)
        # A tool summary redraws the prompt before the shell executes the draft.
        assert COMMAND_OUTPUT_END not in shell.output[start:]
        shell.write(b"\r")
        shell.wait_for_next_prompt(start)
        assert (root / "draft").read_text() == "intact"
        gate.write(b"a")
        shell.wait_for_normalized(b"alt-v (2 pending)")
        complete_turn(shell, gate)
        start = len(shell.output)
        stats = usage_fields(shell, root)
        assert stats == "Model small · Effort high · Tokens 12345 · Quota 5h 0% left", stats
        assert b"Running [" not in normalize_terminal_output(bytes(shell.output[start:]))
        assert sum(r.get("method") == "account/rateLimits/read" for r in requests(root)) == 1
        start = len(shell.output)
        gate.write(b"E")
        shell.wait_for_normalized("Model auto · Tokens 12345".encode(), start=start)
        assert usage_fields(shell, root) == "Model auto · Tokens 12345 · Quota 5h 0% left"
        shell.run_command(b"cjshopt agent-mode stop")
        start = len(shell.output)
        shell.run_command(b"true")
        assert b"Tokens 12345" not in normalize_terminal_output(bytes(shell.output[start:]))


def check_status_toggle(binary, root):
    with fixture(binary, root, config="cjshopt status-line off\n", color=True) as (shell, gate):
        shell.enter_text(b"@@ observe")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(b"Mo")
        shell.wait_for_normalized(b"visible update")
        text = normalize_terminal_output(bytes(shell.output))
        assert b"Running [" not in text and b"Model auto" not in text
        assert b"Tokens 12345" not in text and b"Writing reply" not in text
        start = len(shell.output)
        shell.run_command(b"cjshopt status-line on")
        shell.wait_for_normalized(b"Tokens 12345", start=start)
        text = normalize_terminal_output(bytes(shell.output[start:]))
        assert b"Model auto" in text and b"Quota" not in text and b"Effort" not in text


def check_acp_status(binary, root):
    root = root / "Quota"
    root.mkdir()
    with fixture(binary, root, name="work", protocol="acp") as (shell, gate):
        shell.enter_text(b"@@ observe")
        shell.wait_for_normalized(b"ACP got observe")
        assert usage_fields(shell, root) == "Model auto · Effort default"
        text = normalize_terminal_output(bytes(shell.output))
        assert re.search(rb"\d\d:\d\d:\d\d  ACP got observe\n", text), text[-300:]
        assert b"[work] ACP got" not in text
        start = len(shell.output)
        gate.write(b"T")
        shell.wait_for_normalized(b"Thinking [", start=start)
        assert b"private thought" not in shell.output
        gate.write(b"M")
        shell.wait_for_normalized(b"Inspect files", start=start)
        shell.wait_for_normalized(b"Context 400/8000 tokens", start=start)
        shell.wait_for_normalized(b"Cost 0.012 USD", start=start)
        shell.wait_for_normalized("Model fast · Effort high".encode(), start=start)
        shell.wait_for_normalized(b"[1s]: Inspect files", start=start)
        output = bytes(shell.output[start:])
        assert b"Quota" not in output and b"38;2;" not in output
        gate.write(b"P")
        shell.wait_for_normalized(b"Check the report", start=start)
        output = normalize_terminal_output(bytes(shell.output[start:]))
        assert output.count("• Inspect files\n".encode()) == 1
        assert b"Tool list" not in output and b"in_progress" not in output
        start = len(shell.output)
        gate.write(b"R")
        shell.wait_for_normalized(b"Finished checks", start=start)
        output = normalize_terminal_output(bytes(shell.output[start:]))
        assert output.count("• Read notes.txt\n".encode()) == 1, output[-500:]
        assert output.count("• Failed compile\n".encode()) == 1, output[-500:]
        assert b"private file" not in output
        complete_turn(shell, gate)
        stats = usage_fields(shell, root)
        assert stats == "Model fast · Context 400/8000 tokens · Cost 0.012 USD", stats


def check_exit_guard(binary, root):
    warning = b"An agent is still running."
    for action in ("repeat", "force", "starting", "idle", "never"):
        case = root / action
        case.mkdir()
        if action == "starting":
            (case / "hold-start").touch()
        with fixture(binary, case) as (shell, gate):
            shell.enter_text(b"@@ hold")
            if action == "starting":
                shell.wait_for_file(str(case / "requests"))
                shell.wait_for_normalized(b"Starting [")
                shell.enter_text(b"exit")
                shell.wait_for_normalized(warning)
                shell.enter_text(b"exit -f 23")
                assert wait_for_exit(shell) == 23
                assert (case / "eof").exists()
                continue
            shell.wait_for_normalized(b"received turn 1")
            if action == "repeat":
                gate.write(b"a")
                shell.wait_for_normalized(b"printf safe")
                shell.write(b"\x04")
                shell.wait_for_normalized(warning)
                assert not responses(case) and not (case / "eof").exists()
                shell.run_command(b"printf alive > marker")
                assert (case / "marker").read_text() == "alive"
                start = len(shell.output)
                shell.enter_text(b"exit 23")
                shell.wait_for_normalized(warning, start=start)
                shell.wait_for_normalized(b"exit --force", start=start)
                shell.enter_text(b"exit")
            else:
                if action == "idle":
                    complete_turn(shell, gate)
                elif action == "never":
                    shell.run_command(b"cjshopt exit-confirmation never")
                shell.enter_text(b"exit --force 23" if action == "force" else b"exit 23")
            assert wait_for_exit(shell) == 23
            assert (case / "eof").exists()
            assert not responses(case)
            if action != "repeat":
                assert warning not in shell.output


def check_conversation(binary: str, root: Path):
    with fixture(binary, root) as (shell, gate):
        query = b"'$HOME' $(touch expanded) \nsecond \"line\""
        shell.enter_text(b"@@ " + query)
        shell.wait_for_normalized(b"  received turn 1")
        assert not (root / "expanded").exists()
        text = normalize_terminal_output(bytes(shell.output))
        assert re.search(rb"\d\d:\d\d:\d\d  received turn 1\n", text), text[-300:]
        assert b"[codex] received turn" not in text
        start = len(shell.output)
        shell.run_command(b"printf 'shell-ready\\n'")
        assert b"\nshell-ready\n" in normalize_terminal_output(bytes(shell.output[start:]))
        shell.paste(b"printf 'ac\\n'")
        shell.write(b"\x1b[D" * 4)
        shell.wait_for_normalized(b"printf 'ac\\n'", start=start)
        gate.write(b"u")
        shell.wait_for_normalized(b"  second line", start=start)
        lines = normalize_terminal_output(bytes(shell.output[start:]))
        assert b"          first line\n          second line\n" in lines, lines[-320:]
        shell.write(b"b\r")
        shell.wait_for_normalized(b"\nabc\n", start=start)
        output = normalize_terminal_output(bytes(shell.output[start:]))
        assert output.index(b"\nshell-ready\n") < output.index(b"  first line")
        assert output.index(b"  second line") < output.index(b"\nabc\n")
        complete_turn(shell, gate)
        shell.enter_text(b"continue here", b"\x1bg")
        shell.wait_for_normalized(b"  received turn 2", start=start)
        log = requests(root)
        assert [r["method"] for r in log] == [
            "initialize", "initialized", "thread/start", "account/rateLimits/read", "turn/start", "turn/start"
        ]
        assert [r["params"]["input"][0]["text"] for r in log[-2:]] == [
            query.decode(), "continue here"
        ]
        shell.enter_text(b"exit -f 0")
        assert wait_for_exit(shell) == 0
        assert (root / "eof").exists()
        assert termios.tcgetattr(shell.master_fd)[3] & termios.ICANON


SEND = b"\x1bg"
REVIEW = b"\x1bv"
DOWN = b"\x1b[B"


def check_history(binary, root):
    executor = shlex.quote(shlex.join([sys.executable, str(Path(__file__).resolve()), "--answer"]))
    config = (f"cjshopt agent-mode set --command {executor}\n"
              f"cjshopt agent-mode set --trigger-prefix 'ask:' --command {executor}\n")
    with fixture(binary, root, config=config) as (shell, gate):
        for query, key in [(b"ask: typed", b"\r"), (b"one shot", b"\x1ba"),
                           (b"ask: direct", b"\x1ba")]:
            start = len(shell.output)
            shell.enter_text(query, key)
            shell.wait_for_normalized(b"fixture answer", start=start)
        shell.run_command(b"history -w before")
        history = (root / "before").read_text().splitlines()
        for line in ("ask: typed", "@ one shot", "ask: direct"):
            assert history.count(line) == 1, history
        shell.enter_text(b"@@ ")
        shell.enter_text(b"@@ by prefix")
        shell.wait_for_normalized(b"  received turn 1")
        shell.enter_text(b"by key", SEND)
        shell.wait_for_normalized(b"  steered")
        complete_turn(shell, gate)
        shell.enter_text(b"@@ no duplicate", SEND)
        shell.wait_for_normalized(b"  received turn 2")
        start = len(shell.output)
        complete_turn(shell, gate)
        shell.write(b"\x1b[A\r")
        shell.wait_for_normalized(b"  received turn 3", start=start)
        shell.enter_text(b"reject me", SEND)
        shell.wait_for_normalized(b"rejected the message")
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"@@ reject me", start=start)
        shell.write(b"\x03")
        shell.run_command(b"history -w after")
        history = (root / "after").read_text().splitlines()
        assert [s for s in history if s.startswith("@@")] == [
            "@@ by prefix", "@@ by key", "@@ no duplicate"
        ], history
        assert [r["params"]["input"][0]["text"] for r in requests(root)
                if r.get("method") in ("turn/start", "turn/steer")] == [
                    "by prefix", "by key", "no duplicate", "no duplicate", "reject me"
                ]


def check_decisions(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ decisions")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(b"a")
        shell.wait_for_normalized(b"printf safe")
        shell.wait_for_normalized(b"network")
        shell.wait_for_normalized(b"example.invalid")
        shell.wait_for_normalized(b"remote-fixture")
        shell.run_command(b"printf 'allow\\n'")
        shell.paste(b"printf 'draft\\n'")
        shell.write(REVIEW)
        shell.wait_for_normalized(b"Allow once")
        assert not responses(root)
        shell.write(DOWN * 2 + b"\r")
        shell.wait_for_normalized(b"to confirm")
        assert not responses(root)
        gate.write(b"u")
        shell.wait_for_normalized(b"second line")
        shell.write(REVIEW)
        shell.wait_for_normalized(b"reply to r1")
        assert responses(root) == {"r1": {"decision": "accept"}}
        shell.write(REVIEW + DOWN + b"\r")
        shell.wait_for_normalized(b"reply to 73")
        assert responses(root)[73] == {"permissions": {}, "scope": "turn"}
        shell.write(b"\r")
        shell.wait_for_normalized(b"\ndraft\n")
        gate.write(b"p")
        shell.wait_for_normalized(b"sample.txt")
        shell.wait_for_normalized(b"+approved")
        shell.write(REVIEW + DOWN + b"\r")
        shell.wait_for_normalized(b"reply to 74")
        assert responses(root)[74] == {"decision": "decline"}
        gate.write(b"q")
        shell.wait_for_normalized(b"Which color?")
        shell.write(REVIEW + DOWN * 2 + b"\r")
        shell.wait_for_normalized(b"reply to 75")
        assert responses(root)[75] == {"answers": {"color": {"answers": ["Green"]}}}


def check_cancel(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ cancel")
        shell.wait_for_normalized(b"received turn 1")
        shell.write(b"unused\x03")
        shell.run_command(b"cjshopt agent-mode status")
        shell.wait_for_normalized(b"running in")
        assert not any(r.get("method") == "turn/interrupt" for r in requests(root))
        gate.write(b"a")
        shell.wait_for_normalized(b"printf safe")
        shell.write(REVIEW)
        shell.wait_for_normalized(b"Allow once")
        gate.write(b"r")
        shell.wait_for_file(str(root / "resolved"))
        shell.write(DOWN * 2 + b"\r")
        shell.wait_for_normalized(b"no longer pending")
        assert not responses(root)
        shell.run_command(b"cjshopt agent-mode interrupt")
        shell.wait_for_normalized(b"interrupt ack")
        shell.wait_for_normalized(b"Interrupting [")
        assert b"Turn interrupted" not in shell.output
        gate.write(b"l")
        shell.wait_for_normalized(b"reply to late")
        assert responses(root)["late"]["decision"] in ("cancel", "decline")
        gate.write(b"i")
        shell.wait_for_normalized(b"Turn interrupted")
        shell.write(REVIEW)
        shell.wait_for_normalized(b"No request awaits review")
        shell.enter_text(b"@@ retained")
        shell.wait_for_normalized(b"received turn 2")
        shell.run_command(b"cjshopt agent-mode interrupt")
        shell.wait_for_normalized(b"did not accept the interrupt")
        shell.enter_text(b"too late", SEND)
        shell.wait_for_normalized(b"turn ended before")
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"@@ too late", start=start)
        shell.write(b"\x15")
        shell.run_command(b"history -w saved")
        assert "@@ too late" not in (root / "saved").read_text().splitlines()
        methods = [r.get("method") for r in requests(root)]
        assert methods.count("thread/start") == 1 and methods.count("turn/start") == 2
        assert methods[-1] == "turn/steer"


def check_scope(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ decisions")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(b"p")
        shell.wait_for_normalized(b"sample.txt")
        shell.write(REVIEW + DOWN * 2 + b"\r")
        shell.wait_for_normalized(b"to confirm")
        gate.write(b"c")
        shell.wait_for_normalized(b"reply to 74")
        shell.write(REVIEW)
        shell.wait_for_normalized(b"No request awaits review")
        assert responses(root)[74] == {"decision": "cancel"}
        gate.write(b"v")
        shell.wait_for_normalized(b"reply to item/permissions/requestApproval")
        replies = responses(root)
        for method in ("execCommandApproval", "applyPatchApproval"):
            assert replies[method] == {"decision": "abort"}
        for method in ("item/fileChange/requestApproval", "item/commandExecution/requestApproval"):
            assert replies[method] == {"decision": "cancel"}
        assert replies["item/tool/call"]["success"] is False
        assert replies["mcpServer/elicitation/request"] == {"action": "decline"}
        assert replies["item/tool/requestUserInput"] == {"answers": {}}
        assert replies["item/permissions/requestApproval"] == {"permissions": {}, "scope": "turn"}
        assert b"Secret?" not in shell.output


def check_pasted_keys(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ check permissions")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(b"a")
        shell.wait_for_normalized(b"printf safe")
        shell.write(REVIEW + DOWN * 2 + b"\r")
        shell.wait_for_normalized(b"to confirm")
        shell.paste(REVIEW)
        shell.write(b"\x03")
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"Allow once", start=start)
        assert not responses(root)
        shell.write(DOWN + b"\r")
        shell.wait_for_normalized(b"reply to r1")
        assert responses(root)["r1"] == {"decision": "decline"}


def check_resume(binary, root):
    with fixture(binary, root, options="--resume fixture-thread") as (shell, gate):
        shell.enter_text(b"@@ resume explicitly")
        shell.wait_for_normalized(b"received turn 1")
        assert usage_fields(shell, root) == "Model auto · Effort medium"
        assert [r["method"] for r in requests(root)] == [
            "initialize", "initialized", "thread/read", "thread/resume",
            "account/rateLimits/read", "turn/start"]
        shell.run_command(b"cjshopt agent-mode stop")
        start = len(shell.output)
        shell.enter_text(b"@@ fresh")
        shell.wait_for_normalized(b"received turn 1", start=start)
        assert [r["method"] for r in requests(root)][-3:] == [
            "thread/start", "account/rateLimits/read", "turn/start"]


def check_mismatch(binary, root):
    with fixture(binary, root, options="--resume other-directory",
                 config="cjshopt status-line off\n") as (shell, gate):
        shell.enter_text(b"@@ keep local")
        shell.wait_for_normalized(b"different directory")
        shell.wait_for_normalized(b"to recover your draft")
        assert [r["method"] for r in requests(root)] == [
            "initialize", "initialized", "thread/read"]
        assert "keep local" not in (root / "requests").read_text()
        start = len(shell.output)
        shell.write(REVIEW)
        shell.wait_for_normalized(b"@@ keep local", start=start)
        shell.write(b"\x15")
        shell.run_command(b"history -w saved")
        assert "keep local" not in (root / "saved").read_text()

        shell.run_command(b"cjshopt agent-mode stop")
        shell.run_command(b"cjshopt agent-mode session local --protocol codex --command ./missing "
                          b"--trigger-prefix @@ --key alt-g --review-key alt-v")
        shell.enter_text(b"printf intact > draft", SEND)
        shell.wait_for_normalized(b"could not start the agent")
        start = len(shell.output)
        shell.write(b"\r")
        shell.wait_for_next_prompt(start)
        assert (root / "draft").read_text() == "intact"


def check_disabled(binary, root):
    options = "--key F3 --trigger-prefix 'talk:' --review-key F4"
    with fixture(binary, root, flags=("--no-agent",), controls=options) as (shell, gate):
        shell.run_command(b"talk: printf disabled")
        assert not (root / "server.pid").exists()
        shell.run_command(b"cjshopt agent-mode on")
        shell.enter_text(b"talk: literal ! $((3+2))")
        shell.wait_for_normalized(b"received turn 1")
        assert requests(root)[-1]["params"]["input"][0]["text"] == "literal ! $((3+2))"
        shell.enter_text(b"using F3", b"\x1bOR")
        shell.wait_for_normalized(b"steered")
        gate.write(b"a")
        shell.wait_for_normalized(b"printf safe")
        shell.write(b"\x1bOS" + DOWN + b"\r")
        shell.wait_for_normalized(b"reply to r1")
        assert responses(root)["r1"] == {"decision": "decline"}
        shell.run_command(b"history -w after")
        assert "talk: using F3" in (root / "after").read_text().splitlines()
        shell.run_command(b"cjshopt agent-mode off")
        assert (root / "eof").exists()


def begin_paste(shell, text):
    # Observe the queued bytes before the editor reads them. An empty queue alone
    # cannot distinguish delivery to the editor from a pending PTY write.
    slave = os.open(shell.slave_name, os.O_RDONLY | os.O_NOCTTY)
    pid = shell.process.pid
    try:
        deadline = time.monotonic() + 4
        os.kill(pid, signal.SIGSTOP)
        try:
            while not os.waitpid(pid, os.WUNTRACED | os.WNOHANG)[0]:
                assert time.monotonic() < deadline, "The editor did not stop."
                shell.pump()
            shell.write(b"\x1b[200~" + text)
            assert select.select([slave], [], [], 4)[0], "The PTY did not queue the paste."
        finally:
            os.kill(pid, signal.SIGCONT)
        while select.select([slave], [], [], 0)[0]:
            assert time.monotonic() < deadline, "The editor did not read the paste."
            shell.pump()
    finally:
        os.close(slave)


def check_editing(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ unicode")
        shell.wait_for_normalized(b"received turn 1")
        start = len(shell.output)
        text = "猫α" * 15
        begin_paste(shell, b"printf '%s\\n' '" + text.encode())
        gate.write(b"o")
        shell.wait_for_file(str(root / "resolved"))
        assert b"visible update" not in shell.output[start:]
        shell.write(b"'\x1b[201~")
        shell.wait_for_normalized(b"visible update", start=start)
        fcntl.ioctl(shell.master_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 38, 0, 0))
        os.kill(shell.process.pid, signal.SIGWINCH)
        shell.write(b"\x1b[D!")
        shell.wait_for_normalized(b"!", start=start)
        gate.write(b"u")
        shell.wait_for_normalized(b"second line", start=start)
        shell.write(b"\x1a\r")
        shell.wait_for_normalized(b"\n" + text.encode() + b"\n", start=start)
        output = normalize_terminal_output(bytes(shell.output[start:]))
        for message in (b"  visible update", b"  first line", b"  second line"):
            assert output.count(message) == 1


def check_search_recall(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ recall $(touch should-not-exist)")
        shell.wait_for_normalized(b"received turn 1")
        complete_turn(shell, gate)
        start = len(shell.output)
        shell.write(b"\x12")
        shell.wait_for_normalized(b"history search:", start=start)
        shell.write(b"recall" + DOWN + b"\r")
        shell.wait_for_normalized(b"received turn 2", start=start)
        assert not (root / "should-not-exist").exists()
        assert requests(root)[-1]["params"]["input"][0]["text"] == "recall $(touch should-not-exist)"


def check_literal_editing(binary, root):
    with fixture(binary, root, config="abbr shortword=expanded\n") as (shell, gate):
        shell.write(b"@@ shortword literal\r")
        shell.wait_for_normalized(b"received turn 1")
        assert requests(root)[-1]["params"]["input"][0]["text"] == "shortword literal"
        shell.write(b"printf '%s\\n' shortword \r")
        shell.wait_for_normalized(b"\nexpanded\n")
        shell.enter_text(b"@@ shortword", b"\x0f")
        shell.wait_for_normalized(b"steered")
        assert requests(root)[-1]["params"]["input"][0]["text"] == "shortword"


def check_stream(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ stream")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(b"s")
        shell.wait_for_normalized("π🙂 partial-visible".encode())
        gate.write(b"e")
        shell.wait_for_normalized(b"done streaming")
        output = normalize_terminal_output(bytes(shell.output))
        assert output.count("π🙂 partial-visible and final".encode()) == 1, output[-500:]
        for summary in ("Ran printf check (exit 4)", "Searched for fixture docs", "Read notes.txt",
                        "Ran list_files", "Edited report.txt"):
            assert output.count(f"• {summary}\n".encode()) == 1, (summary, output[-660:])
        for noise in (b"[codex]", b"output once", b"trailing line", b"Command exit",
                      b"raw file contents", b"-old record", b"+new record", b"inProgress"):
            assert noise not in output, noise
        assert re.search(rb"\d\d:\d\d:\d\d  safe text\n", output), output[-500:]
        assert b"          done streaming\n" in output
        assert b"hidden-data" not in shell.output and b"\xc2\x9b" not in shell.output
        assert b"safe text" in output
        start = len(shell.output)
        gate.write(b"C")
        shell.wait_for_normalized(b"Finished tools", start=start)
        text = normalize_terminal_output(bytes(shell.output[start:])).decode()
        summaries = re.findall(r"• (.*)\n", text)
        assert summaries == [
            "Failed python3 - <<'PY' ... (exit 5)", "Declined touch x", "Listed src",
            "Searched for needle", "Interrupted review", "Failed test", "Added a.txt (+1 more)"
        ], summaries
        assert "secret" not in text and "private" not in text
        start = len(shell.output)
        gate.write(b"w")
        shell.wait_for(b"-end", start=start)
        output = normalize_terminal_output(bytes(shell.output[start:]))
        assert re.search(rb"\d\d:\d\d:\d\d  revised answer\n", output)
        assert re.search(rb"\d\d:\d\d:\d\d  first version kept\n", output)
        assert b"          new tail\n" in output
        for text in (b"first version kept", b"new tail", b"earlier line", b"corrected line",
                     b"final text"):
            assert output.count(b"  " + text + b"\n") == 1, text
        assert b"  old tail\n" not in output
        assert b"begin-" in output and b"-end" in output
        assert output.decode().count("猫") == 7000
        assert not re.search(rb"\d\d:\d\d:\d\d  " + "猫".encode(), output)


def check_ownership(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.run_command(b"exec 8> reserved")
        shell.run_command(b"false")
        shell.enter_text(b"@@ stay here")
        shell.wait_for_normalized(b"received turn 1")
        shell.run_command(b"printf '%s\\n' $? > status")
        assert (root / "status").read_text() == "1\n"
        shell.run_command(b"printf private >&8")
        assert (root / "reserved").read_bytes() == b"private"
        shell.run_command(b"jobs > list")
        assert not (root / "list").read_bytes()
        shell.run_command(b"sleep 60 &")
        shell.run_command(b"printf '%s\\n' $! > job")
        job = int((root / "job").read_text())
        try:
            start = len(shell.output)
            cmd = shlex.join([sys.executable, str(Path(__file__).resolve()), "--screen"])
            shell.enter_text((cmd + " > output 2> errors").encode())
            shell.wait_for(b"\x1b[?1049h", start=start)
            gate.write(b"d")
            shell.wait_for_file(str(root / "drained"))
            assert b"before command returns" not in shell.output[start:]
            shell.write(b"return\n")
            shell.wait_for_normalized(b"  before command returns", start=start)
            output = bytes(shell.output[start:])
            assert output.index(b"\x1b[?1049l") < output.index(b"  before command returns")
            assert b"diagnostic-canary" not in output
            assert (root / "output").read_text() == "expected\n"
            assert not (root / "errors").read_bytes()
            shell.run_command(b"printf '%s\\n' $! > again")
            assert int((root / "again").read_text()) == job
            start = len(shell.output)
            os.kill(job, signal.SIGSTOP)
            shell.wait_for_normalized(b"Stopped", start=start)
            shell.run_command(b"exit")
            shell.wait_for_normalized(b"There are stopped jobs.", start=start)
            shell.wait_for_normalized(b"An agent is still running.", start=start)
            shell.write(b"jobs \t")
            shell.wait_for_normalized(b"Completions", start=start)
            gate.write(b"j")
            shell.wait_for_file(str(root / "menu-sent"))
            assert b"after menu" not in shell.output[start:]
            shell.write(b"\x1b")
            shell.wait_for_normalized(b"after menu", start=start)
            shell.write(b"\x15")
        finally:
            try:
                os.kill(job, signal.SIGKILL)
            except ProcessLookupError:
                pass
        shell.run_command(b"mkdir next && cd next")
        shell.wait_for_normalized(b"Session directory")
        shell.enter_text(b"@@ steer here")
        shell.wait_for_normalized(b"steered")
        assert requests(root)[-1]["params"]["threadId"] == "fixture-thread"
        shell.run_command(b"cjshopt agent-mode stop")
        assert (root / "eof").exists()


def check_pressure(binary, root):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ load")
        shell.wait_for_normalized(b"received turn 1")
        start = len(shell.output)
        shell.enter_text(b"read reply")
        shell.wait_for(b"\x1b]133;C", start=start)
        gate.write(b"b")
        shell.wait_for_file(str(root / "flooded"))
        assert b"after-load" not in shell.output[start:]
        shell.write(b"resume\n")
        # Allow the PTY to drain a full backlog without parsing every prefix as ANSI.
        shell.wait_for(b"after-load", timeout=15, start=start)
        assert b"omitted" in shell.output[start:]
        assert b"private-diagnostic" not in shell.output
        assert len(shell.output) - start < 600000
        shell.write(REVIEW + DOWN + b"\r")
        shell.wait_for_normalized(b"reply to limit", start=start)
        assert responses(root)["limit"] == {"decision": "decline"}
        start = len(shell.output)
        shell.enter_text(b"read next")
        shell.wait_for(b"\x1b]133;C", start=start)
        gate.write(b"t")
        shell.wait_for_file(str(root / "long-done"))
        shell.write(b"ok\n")
        shell.wait_for(b"omitted", timeout=15, start=start)
        shell.wait_for_normalized(b"cjsh> \nModel ", timeout=15, start=start)
        assert b"unbroken" in shell.output[start:] and b"omitted" in shell.output[start:]
        assert len(shell.output) - start < 600000


def check_failure(binary, root, action):
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ broken")
        shell.wait_for_normalized(b"received turn 1")
        gate.write(action)
        if action == b"h":
            shell.wait_for_file(str(root / "stalled"))
            shell.enter_text(b"x" * 4096, SEND)
            shell.run_command(b"cjshopt agent-mode stop")
        else:
            shell.wait_for_normalized(b"Session lost")
            shell.run_command(b"cjshopt agent-mode stop")
        shell.run_command(b"printf ok > usable")
        assert (root / "usable").read_text() == "ok"


def check_failures(binary, root):
    for action in (b"m", b"x", b"z", b"h"):
        with tempfile.TemporaryDirectory(dir=root) as case:
            check_failure(binary, Path(case), action)


def check_helper_exit(binary, root):
    os.mkfifo(root / "holder")
    with fixture(binary, root) as (shell, gate):
        shell.enter_text(b"@@ start helper")
        shell.wait_for_normalized(b"received turn 1")
        descriptor = os.open(root / "holder", os.O_RDONLY | os.O_NONBLOCK)
        try:
            gate.write(b"k")
            assert select.select([descriptor], [], [], 3)[0]
            helper = int(os.read(descriptor, 32))
            try:
                shell.wait_for_normalized(b"Session lost")
                assert select.select([descriptor], [], [], 3)[0]
                assert not os.read(descriptor, 1)
            except BaseException:
                try:
                    os.kill(helper, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                raise
        finally:
            os.close(descriptor)


def screen():
    # The command redirects both output streams. It retains a terminal on stdin.
    assert os.path.samestat(os.fstat(8), os.stat("reserved"))
    os.write(0, b"\x1b[?1049h")
    assert sys.stdin.readline().strip() == "return"
    print("expected")
    os.write(0, b"\x1b[?1049l")

def main():
    if sys.argv[1:] == ["--screen"]:
        screen()
        return
    if sys.argv[1:] == ["--acp"]:
        acp_server()
        return
    if sys.argv[1:] == ["--server"]:
        serve()
        return
    if sys.argv[1:] == ["--answer"]:
        sys.stdin.buffer.read()
        send(text="fixture answer")
        return
    executable = cjsh_binary_argument()
    if executable is None:
        sys.exit(2)
    for check in (check_conversation, check_live_status, check_status_toggle, check_acp_status,
                  check_exit_guard, check_history, check_decisions, check_cancel, check_scope,
                  check_pasted_keys, check_stream, check_ownership, check_pressure, check_failures,
                  check_helper_exit,
                  check_resume, check_mismatch, check_disabled, check_editing, check_search_recall,
                  check_literal_editing, check_acp, check_acp_without_updates, check_steering_order,
                  check_session_options):
        with tempfile.TemporaryDirectory(prefix="cjsh-session-") as directory:
            check(executable, Path(directory))
            print(f"{check.__name__} passed", flush=True)


if __name__ == "__main__":
    main()
