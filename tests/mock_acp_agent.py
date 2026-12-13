#!/usr/bin/env python3
"""Minimal ACP agent over stdio used by the Kate AI integration test.

Speaks initialize, session/new, session/prompt, session/cancel, and can issue
session/request_permission, fs/*, and terminal/* back to the client.
"""

import json
import sys
import time

SCENARIO = sys.argv[1] if len(sys.argv) > 1 else "echo"
NEXT_ID = 1000
SESSION_ID = "sess_kateai_test"
CURRENT_MODEL = "grok-4.5"
CURRENT_EFFORT = "medium"
CURRENT_MODE = "default"
AUTHENTICATED = False
AUTH_METHOD_SEEN = None
AUTH_API_KEY_SEEN = None
SYSTEM_PROMPT_APPEND_SEEN = None
PROMPT_COUNT = 0
TOOL_QUESTION_COUNT = 0
EFFORT_CONFIG_ID = {
    "mistral-thinking": "thinking",
    "codex-options": "reasoning_effort",
}.get(SCENARIO, "thinking_level")


def model_config(current, extra=False):
    options = [
        {
            "group": "grok",
            "name": "Grok",
            "options": [
                {"name": "Grok 4", "value": "grok-4"},
                {"name": "Grok 4.5", "value": "grok-4.5"},
            ],
        }
    ]
    if extra:
        options[0]["options"].append({"name": "Grok 4.7", "value": "grok-4.7"})
    return {
        "id": "model",
        "name": "Model",
        "category": "model",
        "type": "select",
        "currentValue": current,
        "options": options,
    }


def mode_config():
    return {
        "id": "mode",
        "name": "Mode",
        "category": "mode",
        "type": "select",
        "currentValue": "code",
        "options": [{"name": "Code", "value": "code"}],
    }


def effort_config(current):
    if SCENARIO == "mistral-thinking":
        # Mistral's vibe-acp advertises its thinking level with the category
        # and id "thinking" instead of Zed's "thought_level" category.
        return {
            "id": "thinking",
            "name": "Thinking",
            "category": "thinking",
            "type": "select",
            "currentValue": current,
            "options": [
                {"name": "Low", "value": "low"},
                {"name": "High", "value": "high"},
                {"name": "Max", "value": "max"},
            ],
        }
    # The effort/thought-level selector agents expose as a session config
    # option (Zed's thought_level category; Claude and Gemini advertise their
    # thinking levels this way).
    return {
        "id": EFFORT_CONFIG_ID,
        "name": "Thinking level",
        "category": "thought_level",
        "type": "select",
        "currentValue": current,
        "options": [
            {"name": "Minimal", "value": "minimal"},
            {"name": "Low", "value": "low"},
            {"name": "Medium", "value": "medium"},
            {"name": "High", "value": "high"},
        ],
    }


def full_options(model, effort):
    return [model, mode_config(), effort_config(effort)]


def drift_model_config(current):
    # Options of the model-drift scenario: an agent that keeps its selected
    # model outside the client's control (like Mistral Vibe).
    return {
        "id": "model",
        "name": "Model",
        "category": "model",
        "type": "select",
        "currentValue": current,
        "options": [
            {"name": "GLM 5.3", "value": "glm-5-3"},
            {"name": "Mistral Medium 3.5", "value": "mistral-medium-3.5"},
        ],
    }


def send(message):
    sys.stdout.write(json.dumps(message, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def result(request_id, payload):
    send({"jsonrpc": "2.0", "id": request_id, "result": payload})


def error(request_id, message, code=-32000, data=None):
    body = {"code": code, "message": message}
    if data is not None:
        body["data"] = data
    send({"jsonrpc": "2.0", "id": request_id, "error": body})


def notify(method, params):
    send({"jsonrpc": "2.0", "method": method, "params": params})


def read_message():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            return json.loads(line)
        except json.JSONDecodeError:
            continue
    return None


def wait_for_client_reply(request_id):
    while True:
        message = read_message()
        if message is None:
            return None
        if message.get("id") == request_id:
            return message
        handle(message)


def call_client(method, params):
    return wait_for_client_reply(request_no_wait(method, params))


def session_update(update, session_id=SESSION_ID):
    notify("session/update", {"sessionId": session_id, "update": update})


def request_no_wait(method, params):
    """Send a request without blocking for the reply, so the client can be put
    into the position of having two questions outstanding at once."""
    global NEXT_ID
    request_id = NEXT_ID
    NEXT_ID += 1
    send({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params})
    return request_id


def ask_permission(tool_call_id):
    session_update(
        {
            "sessionUpdate": "tool_call",
            "toolCallId": tool_call_id,
            "name": "write_file",
            "title": "Write notes.txt",
            "kind": "edit",
            "status": "pending",
        }
    )
    return request_no_wait(
        "session/request_permission",
        {
            "sessionId": SESSION_ID,
            "toolCall": {"toolCallId": tool_call_id, "title": "Write notes.txt", "kind": "edit"},
            "options": [
                {"optionId": "allow-once", "name": "Allow once", "kind": "allow_once"},
                {"optionId": "reject-once", "name": "Reject", "kind": "reject_once"},
            ],
        },
    )


def outcome_summary(outcome):
    if not outcome:
        return "unanswered"
    if outcome.get("outcome") == "cancelled":
        return "cancelled"
    return outcome.get("optionId") or "unknown"


def handle_prompt(request_id, params):
    # Text blocks are joined by a line break, as a real agent reads them.
    # user_text is the first block, the message the user typed: agents answer
    # that, not the editor context or the session notes sent after it.
    texts = [
        block.get("text") or ""
        for block in params.get("prompt") or []
        if isinstance(block, dict) and block.get("type") == "text"
    ]
    text = "\n".join(texts)
    user_text = texts[0] if texts else ""

    if SCENARIO == "gemini-todos":
        session_update({"sessionUpdate": "tool_call", "toolCallId": "gemini-todos", "name": "write_todos",
                        "title": "write_todos", "kind": "other", "status": "in_progress",
                        "rawInput": {"todos": [{"description": "Investigate", "status": "in_progress"},
                                               {"description": "Waiting for input", "status": "blocked"}]}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "gemini-todos", "status": "completed"})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "agent-todos":
        # OpenCode-style generic title and late, evolving rawInput.
        session_update({"sessionUpdate": "tool_call", "toolCallId": "todo1", "title": "todowrite",
                        "kind": "other", "status": "pending", "rawInput": {}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "todo1", "status": "in_progress",
                        "rawInput": {"todos": [{"content": "Old input", "status": "pending"}]}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "todo1", "status": "completed",
                        "rawInput": {"todos": [{"content": "First", "status": "completed"},
                                               {"content": "Second", "status": "in_progress"},
                                               {"id": "skip", "content": "Skipped", "status": "cancelled"}]}})
        time.sleep(0.35)
        # Some adapters only identify the tool on a later update.
        session_update({"sessionUpdate": "tool_call", "toolCallId": "late-todo", "title": "Working",
                        "kind": "other", "status": "pending"})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "late-todo", "name": "TodoWrite",
                        "status": "completed", "rawInput": {"todos": [{"content": "Late name", "status": "pending"}]}})
        # Failed calls must not replace the last successful checklist.
        session_update({"sessionUpdate": "tool_call", "toolCallId": "todo2", "name": "TodoWrite",
                        "title": "Update tasks", "status": "in_progress",
                        "rawInput": {"todos": [{"content": "Failed", "status": "pending"}]}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "todo2", "status": "failed"})
        # An empty list is an intentional clear.
        session_update({"sessionUpdate": "tool_call", "toolCallId": "todo3", "name": "TodoWrite",
                        "title": "Clear tasks", "status": "completed", "rawInput": {"todos": []}})
        session_update({"sessionUpdate": "plan", "entries": [{"content": "Protocol plan", "status": "pending", "priority": "medium"}]})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO in ("codex-activity", "codex-mixed"):
        start = {"agentThreadId": "child-thread", "agentPath": "/root/Scout", "activityKind": "started"}
        session_update({"sessionUpdate": "tool_call", "toolCallId": "activity-start", "title": "Start subagent Scout",
                        "kind": "other", "status": "in_progress", "rawInput": start})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "activity-start", "status": "completed"})
        time.sleep(0.5)
        if SCENARIO == "codex-mixed":
            session_update({"sessionUpdate": "subagent_update", "sessionId": "child-thread", "title": "Scout",
                            "state": {"state": "running"}, "capabilities": {"cancel": {}}})
            time.sleep(0.3)
            session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "Native report"}}, "child-thread")
            session_update({"sessionUpdate": "subagent_update", "sessionId": "child-thread",
                            "state": {"state": "idle", "stopReason": "end_turn"}})
        else:
            session_update({"sessionUpdate": "tool_call", "toolCallId": "child-read",
                            "title": "Read parser", "status": "in_progress"}, "child-thread")
            session_update({"sessionUpdate": "agent_message_chunk",
                            "content": {"type": "text", "text": "Found the parser."}}, "child-thread")
            time.sleep(0.35)
            end = {"agentThreadId": "child-thread", "agentPath": "/root/Scout", "activityKind": "completed"}
            session_update({"sessionUpdate": "tool_call", "toolCallId": "activity-end", "title": "Complete subagent Scout",
                            "kind": "other", "status": "in_progress", "rawInput": end})
            session_update({"sessionUpdate": "tool_call_update", "toolCallId": "activity-end", "status": "completed",
                            "content": [{"type": "content", "content": {"type": "text", "text": "Final parser report."}}]})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "subagent-terminal-only":
        session_update({"sessionUpdate": "subagent_update", "sessionId": "fast-child", "title": "Fast scout",
                        "state": {"state": "idle", "stopReason": "end_turn",
                                  "result": [{"type": "text", "text": "Finished in one update."}]}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "codex-spawn-failed":
        session_update({"sessionUpdate": "tool_call", "toolCallId": "failed-spawn", "title": "spawnAgent",
                        "kind": "other", "status": "failed", "rawInput": {"senderThreadId": SESSION_ID,
                        "receiverThreadIds": ["failed-child"], "agentsStates": {}, "prompt": "Try to delegate"}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "codex-collab":
        def collab(call_id, title, status, receivers, states, prompt=None, update=False):
            args = {"senderThreadId": SESSION_ID, "receiverThreadIds": receivers, "agentsStates": states}
            if prompt is not None:
                args["prompt"] = prompt
            event = {"sessionUpdate": "tool_call_update" if update else "tool_call",
                     "toolCallId": call_id, "status": status, "rawInput": args}
            if title is not None:
                event.update(title=title, kind="other")
            session_update(event)

        # A partial spawn can be named before the adapter knows its input.
        session_update({"sessionUpdate": "tool_call", "toolCallId": "spawn1", "title": "spawnAgent",
                        "kind": "other", "status": "in_progress", "rawInput": {}})
        # Exercise the client's existing compatibility rule for an id-less update.
        session_update({"sessionUpdate": "tool_call_update", "status": "completed", "rawInput": {
            "senderThreadId": SESSION_ID, "receiverThreadIds": ["worker-a"],
            "agentsStates": {"worker-a": {"status": "running"}}, "prompt": "Inspect parser"}})
        collab("spawn2", "spawnAgent", "in_progress", [], {}, "Inspect tests")
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "spawn2", "status": "completed",
                        "rawOutput": {"receiverThreadIds": ["worker-b"],
                                      "agentsStates": {"worker-b": {"status": "running"}}}})
        time.sleep(0.8)
        collab("wait1", "wait", "completed", ["worker-a", "worker-b"],
               {"worker-a": {"status": "completed", "message": "Parser report"},
                "worker-b": {"status": "running"}})
        time.sleep(0.4)
        collab("wait2", "wait", "completed", ["worker-b"],
               {"worker-b": {"status": "errored", "message": "Tests unavailable"}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "subagent-many":
        for index in range(260):
            child = f"child-{index}"
            session_update({"sessionUpdate": "subagent_update", "sessionId": child,
                            "state": {"state": "running"}})
            session_update({"sessionUpdate": "subagent_update", "sessionId": child,
                            "state": {"state": "idle", "stopReason": "end_turn"}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "subagent-unknown":
        session_update({"sessionUpdate": "subagent_update", "sessionId": "child", "title": "Scout",
                        "state": {"state": "running"}})
        result(request_id, {"stopReason": "end_turn"})
        time.sleep(0.3)
        session_update({"sessionUpdate": "subagent_update", "sessionId": "child", "state": {"state": "unknown"}})
        time.sleep(1.0)
        session_update({"sessionUpdate": "subagent_update", "sessionId": "child", "state": {"state": "running"}})
        time.sleep(0.4)
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "Finished later."}}, "child")
        session_update({"sessionUpdate": "subagent_update", "sessionId": "child",
                        "state": {"state": "idle", "stopReason": "end_turn"}})
        time.sleep(0.1)
        session_update({"sessionUpdate": "subagent_update", "sessionId": "child", "title": "Scout updated"})
        return

    if SCENARIO == "subagent-sessions":
        def announce(child, title, state, **fields):
            session_update(dict(sessionUpdate="subagent_update", sessionId=child,
                                title=title, state=state, **fields))

        def text_block(text):
            return {"type": "text", "text": text}

        for child, title in (("scout", "Scout"), ("reviewer", "Reviewer")):
            announce(child, title, {"state": "running"},
                     capabilities={"cancel": {}} if child == "reviewer" else {})
            session_update({"sessionUpdate": "session_message", "messageId": "task",
                            "senderSessionId": SESSION_ID, "recipientSessionId": child,
                            "content": [text_block(f"Check the {child} assignment.")]}, child)
            session_update({"sessionUpdate": "tool_call", "toolCallId": "shared-id",
                            "status": "in_progress", "title": f"Inspecting {child} files"}, child)
            session_update({"sessionUpdate": "tool_call_update", "toolCallId": "shared-id",
                            "status": "in_progress",
                            "content": [{"type": "content", "content": text_block(f"Read {child} data.\n")}]}, child)
            session_update({"sessionUpdate": "agent_message_chunk",
                            "content": text_block(f"Live {child} finding.")}, child)

        session_update({"sessionUpdate": "tool_call", "toolCallId": "spawn", "title": "spawn_agent",
                        "kind": "other", "status": "in_progress"})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "spawn", "status": "completed",
                        "content": [{"type": "session", "sessionId": "scout"}]})
        session_update({"sessionUpdate": "agent_message_chunk", "content": text_block("Wrong session")}, "stale")
        session_update({"sessionUpdate": "agent_message_chunk", "content": text_block("Parent response.")})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "copilot-subagents":
        for task_id, label in (("alpha", "Alpha"), ("beta", "Beta")):
            session_update({"sessionUpdate": "tool_call", "toolCallId": task_id, "title": "Working", "kind": "other",
                            "status": "in_progress", "rawInput": {"agent_type": label, "prompt": "Inspect " + label}})
        for task_id, text in (("alpha", "Alpha finding."), ("beta", "Beta finding.")):
            session_update({"sessionUpdate": "agent_message_chunk", "_meta": {"github.com/copilot": {"agentId": task_id}},
                            "content": {"type": "text", "text": text}})
        time.sleep(0.7)
        for task_id, report in (("alpha", "Alpha final."), ("beta", "Beta final.")):
            session_update({"sessionUpdate": "tool_call_update", "toolCallId": task_id, "status": "completed",
                            "rawOutput": {"content": [{"type": "text", "text": report}]}})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "Parent answer."}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "qwen-early-subagent":
        meta = {"parentToolCallId": "qwen-parent", "subagentType": "Explore", "provenance": "subagent"}
        session_update({"sessionUpdate": "tool_call", "toolCallId": "qwen-child", "title": "Read parser",
                        "kind": "read", "status": "in_progress", "_meta": meta})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "qwen-child", "status": "completed"})
        session_update({"sessionUpdate": "agent_message_chunk", "_meta": meta,
                        "content": {"type": "text", "text": "Early child finding."}})
        session_update({"sessionUpdate": "tool_call", "toolCallId": "qwen-parent", "title": "Working",
                        "kind": "other", "status": "pending", "rawInput": {}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "qwen-parent", "status": "in_progress",
                        "rawInput": {"subagent_type": "Explore", "description": "Investigate"}})
        time.sleep(0.7)
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "qwen-parent", "status": "completed"})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "Parent answer."}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO in ("flat-subagent", "late-subagent", "qwen-subagent"):
        session_update({"sessionUpdate": "tool_call", "toolCallId": "task", "title": "Working" if SCENARIO == "late-subagent" else ("agent" if SCENARIO == "qwen-subagent" else "task"),
                        "kind": "other", "status": "pending", "rawInput": {}})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "task", "status": "in_progress",
                        "rawInput": {"subagent_type": "Explorer", "description": "Investigate the parser"}})
        meta = ({"parentToolCallId": "task", "subagentType": "Explorer", "provenance": "subagent"}
                if SCENARIO == "qwen-subagent" else {"claudeCode": {"parentToolUseId": "task", "toolName": "Read"}})
        session_update({"sessionUpdate": "tool_call", "toolCallId": "read", "kind": "read",
                        "title": "Reading parser.cpp", "status": "in_progress", "_meta": meta})
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "read", "status": "completed"})
        session_update({"sessionUpdate": "agent_message_chunk", "_meta": meta,
                        "content": {"type": "text", "text": "Found the parser."}})
        time.sleep(0.8)
        session_update({"sessionUpdate": "tool_call_update", "toolCallId": "task", "status": "completed",
                        "rawOutput": {"result": "The parser handles multiline input."}})
        session_update({"sessionUpdate": "agent_message_chunk",
                        "content": {"type": "text", "text": "Parent response."}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "host-subagent":
        if user_text == "Delegate through Kate.":
            response = call_client("_kateai/new_task", {"sessionId": SESSION_ID,
                                   "agent": "scout", "description": "Locate the parser"})
            answer = (response.get("result") or {}).get("content", "Delegation failed.")
        else:
            session_update({"sessionUpdate": "tool_call", "toolCallId": "read", "name": "read",
                            "title": "Reading parser.cpp", "status": "in_progress"})
            time.sleep(0.5)
            session_update({"sessionUpdate": "tool_call_update", "toolCallId": "read", "status": "completed"})
            answer = "The parser lives in parser.cpp."
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": answer}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "agy-protocol":
        # Verify null-id notification is ignored cleanly as a notification,
        # usage_update and current_mode_update work, and cancelled tool status
        # + resource_link/image content blocks are handled without leaking JSON.
        send({
            "jsonrpc": "2.0",
            "id": None,
            "method": "session/update",
            "params": {
                "sessionId": SESSION_ID,
                "update": {"sessionUpdate": "usage_update", "used": 1234, "size": 1048576},
            },
        })
        session_update({"sessionUpdate": "current_mode_update", "currentModeId": CURRENT_MODE})
        session_update({
            "sessionUpdate": "tool_call",
            "toolCallId": "call_cancel",
            "name": "run_command",
            "kind": "execute",
            "title": "Run build",
            "rawInput": {"CommandLine": "cmake --build build"},
            "status": "cancelled",
            "content": [{"type": "image", "mimeType": "image/png", "data": "AAAA"}],
        })
        summary = f"auth={AUTH_METHOD_SEEN};key={AUTH_API_KEY_SEEN};mode={CURRENT_MODE};sys={SYSTEM_PROMPT_APPEND_SEEN}"
        session_update({
            "sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": summary},
        })
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "acp-all-tools":
        # Exercises all newly added ACP client tools over JSON-RPC.
        cwd = user_text.strip()
        f1 = f"{cwd}/alpha.txt"
        f2 = f"{cwd}/beta.txt"
        r_list = call_client("fs/list_directory", {"sessionId": SESSION_ID, "path": cwd})
        r_glob = call_client("fs/glob", {"sessionId": SESSION_ID, "path": cwd, "pattern": "*.txt"})
        r_grep = call_client("fs/grep", {"sessionId": SESSION_ID, "path": cwd, "pattern": "hello"})
        r_edit = call_client("fs/edit_file", {
            "sessionId": SESSION_ID,
            "path": f1,
            "old_string": "hello world",
            "new_string": "hello acp",
        })
        r_multi = call_client("fs/multi_edit_file", {
            "sessionId": SESSION_ID,
            "path": f1,
            "edits": [
                {"old_string": "hello acp", "new_string": "hi acp"},
                {"old_string": "line2", "new_string": "lineTWO"},
            ],
        })
        patch = (
            f"--- a/alpha.txt\n+++ b/alpha.txt\n"
            f"@@ -1,2 +1,2 @@\n"
            f"-hi acp\n+patched acp\n lineTWO\n"
        )
        r_patch = call_client("_kateai/apply_patch", {"sessionId": SESSION_ID, "patch": patch})
        r_del = call_client("fs/delete_file", {"sessionId": SESSION_ID, "path": f2})
        r_exit = call_client("_kateai/exit_plan_mode", {"sessionId": SESSION_ID})
        r_term = call_client("terminal/create", {
            "sessionId": SESSION_ID,
            "command": "cat",
            "cwd": cwd,
            "env": {"TEST_ENV_MAP": "yes"},
        })
        term_id = (r_term or {}).get("result", {}).get("terminalId", "")
        r_in = call_client("terminal/send_input", {
            "sessionId": SESSION_ID,
            "terminalId": term_id,
            "input": "ping\n",
            "eof": True,
        })
        call_client("terminal/wait_for_exit", {"sessionId": SESSION_ID, "terminalId": term_id})
        r_out = call_client("terminal/output", {"sessionId": SESSION_ID, "terminalId": term_id})
        call_client("terminal/release", {"sessionId": SESSION_ID, "terminalId": term_id})
        report = {
            "list": "result" in (r_list or {}),
            "glob": "alpha.txt" in ((r_glob or {}).get("result", {}).get("content", "")),
            "grep": "hello world" in ((r_grep or {}).get("result", {}).get("content", "")),
            "edit": "result" in (r_edit or {}),
            "multi": "result" in (r_multi or {}),
            "patch": "result" in (r_patch or {}),
            "del": "result" in (r_del or {}),
            "exit_plan": (r_exit or {}).get("result", {}).get("ok") is True,
            "term_in": (r_in or {}).get("result", {}).get("bytesWritten", 0) == 5,
            "term_out": "ping" in ((r_out or {}).get("result", {}).get("output", "")),
        }
        session_update({
            "sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": json.dumps(report, separators=(",", ":"))},
        })
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "prompt-probe":
        # Reports every text block the prompt carried, so a test can see what
        # the agent was sent and what it was not.
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "\n---\n".join(texts)},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "prompt-blocks":
        # Reports the text blocks in order, with their audience annotations,
        # so a test can pin what the agent receives as the user's message.
        blocks = []
        for block in params.get("prompt") or []:
            if not isinstance(block, dict) or block.get("type") != "text":
                continue
            annotations = block.get("annotations") or {}
            blocks.append(
                {
                    "text": block.get("text") or "",
                    "audience": annotations.get("audience") or [],
                }
            )
        session_update({
            "sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": json.dumps(blocks, separators=(",", ":"))},
        })
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "kateai-ext":
        # Kate's client methods called by their extension names, as the
        # capability advertises them.
        call_client(
            "_kateai/suggest",
            {"sessionId": SESSION_ID, "suggestion": "extract a helper", "path": "/tmp/a.cpp", "line": 3},
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "ext-ok"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "host-tools":
        call_client("_kateai/think", {"thought": "planning delegation"})
        task_resp = call_client(
            "_kateai/new_task",
            {"agent": "reviewer", "description": "Inspect the diff"},
        )
        tx_resp = call_client(
            "_kateai/subagent_transcript",
            {"task_id": "t-1"},
        )
        task_out = (task_resp.get("result") or {}).get("content", "")
        tx_out = (tx_resp.get("result") or {}).get("content", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"host-ok|{task_out}|{tx_out}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "flaky-model-unreachable":
        global PROMPT_COUNT
        PROMPT_COUNT += 1
        if PROMPT_COUNT == 1:
            error(
                request_id,
                "Agent execution error: model unreachable: Error 502, Message: Bad Gateway: Failed to connect to backend API, Status: 502 Bad Gateway",
                -32603,
            )
            return
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "model-unreachable-recovered"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO in ("flaky", "flaky-persistent"):
        # A transient drop of the agent's stream to its model provider: the
        # turn fails mid-response and Rust agents report the hyper/reqwest
        # transport error verbatim. "flaky" recovers on the next attempt;
        # "flaky-persistent" never does, so the client exhausts its budget.
        PROMPT_COUNT += 1
        if SCENARIO == "flaky" and PROMPT_COUNT > 1:
            kind = "nudged" if "transient network error" in text else "replayed"
            session_update(
                {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": "flaky-recovered:" + kind},
                }
            )
            result(request_id, {"stopReason": "end_turn"})
            return
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "partial answer"},
            }
        )
        error(
            request_id,
            "peer closed connection without sending complete message body (incomplete chunked read)",
            -32603,
        )
        return

    if SCENARIO in ("output-limit", "output-limit-persistent"):
        # Mistral Vibe's failure mode for a large file: the model announces the
        # write, then the completion is cut off at the output token limit, so
        # the turn ends with stopReason "max_tokens" and no tool call ran.
        # "output-limit" recovers once the client nudges it to split the write;
        # "output-limit-persistent" never does, so the client exhausts its budget.
        PROMPT_COUNT += 1
        if SCENARIO == "output-limit" and PROMPT_COUNT > 1:
            kind = "nudged" if "output token limit" in text else "replayed"
            session_update(
                {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": "output-limit-recovered:" + kind},
                }
            )
            result(request_id, {"stopReason": "end_turn"})
            return
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "Now I will write the file"},
            }
        )
        result(request_id, {"stopReason": "max_tokens"})
        return

    if SCENARIO == "effort-drift":
        # The agent drops its thinking level mid-turn (an adaptive agent
        # deciding on its own). A client that forces a configured level must
        # push it back; the turn is held open until that push arrives.
        session_update(
            {
                "sessionUpdate": "config_option_update",
                "configOptions": full_options(model_config(CURRENT_MODEL), "low"),
            }
        )
        while True:
            message = read_message()
            if message is None:
                return
            if (
                message.get("method") == "session/set_config_option"
                and (message.get("params") or {}).get("configId") == EFFORT_CONFIG_ID
            ):
                handle(message)
                session_update(
                    {
                        "sessionUpdate": "agent_message_chunk",
                        "content": {"type": "text", "text": "effort:" + CURRENT_EFFORT},
                    }
                )
                result(request_id, {"stopReason": "end_turn"})
                return
            handle(message)

    if SCENARIO == "model-drift":
        # The agent switched its model behind the client's back mid-turn and
        # reports it; a client that pins the configured model must push it
        # back instead of following the switch.
        session_update(
            {
                "sessionUpdate": "config_option_update",
                "configOptions": [drift_model_config("glm-5-3"), mode_config()],
            }
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "drifted"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "stringid":
        # JSON-RPC lets a reply quote the request id as a string. session/prompt
        # has no timeout, so a client that cannot match the id never finishes the
        # turn at all.
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "string-id-ok"},
            }
        )
        result(str(request_id), {"stopReason": "end_turn"})
        return

    if SCENARIO == "toolstream":
        # A tool that reports its execution in pieces. Real agents send
        # tool_call_update with status "in_progress" and a growing content array
        # long before the terminal update: those in-progress updates are what the
        # card should stream, instead of showing nothing until the tool ends.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_stream",
                "name": "bash",
                "title": "Run build",
                "kind": "execute",
                "status": "pending",
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_stream",
                "status": "in_progress",
                "content": [
                    {"type": "content", "content": {"type": "text", "text": "scanning dependencies"}}
                ],
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_stream",
                "status": "in_progress",
                "content": [
                    {"type": "content", "content": {"type": "text", "text": "scanning dependencies"}},
                    {"type": "content", "content": {"type": "text", "text": "building target"}},
                ],
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_stream",
                "status": "completed",
                "content": [
                    {"type": "content", "content": {"type": "text", "text": "scanning dependencies"}},
                    {"type": "content", "content": {"type": "text", "text": "building target"}},
                    {"type": "content", "content": {"type": "text", "text": "build finished"}},
                ],
            }
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "streamed"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission":
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_perm",
                "name": "write_file",
                "title": "Write notes.txt",
                "kind": "edit",
                "status": "pending",
            }
        )
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {"toolCallId": "call_perm", "title": "Write notes.txt", "kind": "edit"},
                "options": [
                    {"optionId": "allow-once", "name": "Allow once", "kind": "allow_once"},
                    {"optionId": "reject-once", "name": "Reject", "kind": "reject_once"},
                ],
            },
        )
        option = (((response or {}).get("result") or {}).get("outcome") or {}).get("optionId")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"permission:{option}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission-question":
        # An agent without ask_user tunnels its question through permission:
        # the options are answer labels, not allow/reject decisions.
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "question": "Which strategy should I use?",
                "toolCall": {
                    "toolCallId": "call_question",
                    "title": "Ask a question",
                    "kind": "other",
                    "rawInput": {"message": "An answer is required."},
                },
                "options": [
                    {"optionId": "opt-conservative", "name": "conservative"},
                    {"optionId": "opt-balanced", "name": "balanced"},
                ],
            },
        )
        option = (((response or {}).get("result") or {}).get("outcome") or {}).get("optionId")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"choice:{option}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission-question-schema":
        # Real ACP agents follow PermissionOption.kind ("allow_once"/"reject_once")
        # even when tunnelling AskUserQuestion through session/request_permission,
        # and may provide distinct label vs name fields after an initial tool_call.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_ask_schema",
                "name": "AskUserQuestion",
                "title": "AskUserQuestion",
                "kind": "other",
                "status": "in_progress",
                "rawInput": {
                    "questions": [
                        {
                            "question": "Which database should I configure?",
                            "options": [
                                {"label": "PostgreSQL"},
                                {"label": "SQLite"},
                            ],
                        }
                    ]
                },
            }
        )
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {
                    "toolCallId": "call_ask_schema",
                    "title": "AskUserQuestion",
                    "kind": "other",
                },
                "options": [
                    {
                        "optionId": "opt-pg",
                        "name": "pg",
                        "label": "PostgreSQL (Recommended)",
                        "kind": "allow_once",
                    },
                    {
                        "optionId": "opt-sqlite",
                        "name": "sqlite",
                        "label": "SQLite",
                        "kind": "allow_once",
                    },
                    {
                        "optionId": "opt-cancel",
                        "name": "Cancel",
                        "kind": "reject_once",
                    },
                ],
            },
        )
        outcome = ((response or {}).get("result") or {}).get("outcome") or {}
        option = outcome.get("optionId") or outcome.get("outcome")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"choice:{option}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "elicitation-oneof":
        # ACP v2 elicitation with oneOf [{const, title}]: synchronous listeners
        # answering inside questionAsked must still map title -> const.
        reply = call_client(
            "elicitation/create",
            {
                "sessionId": SESSION_ID,
                "message": "Select validation strictness",
                "requestedSchema": {
                    "type": "object",
                    "properties": {
                        "mode": {
                            "type": "string",
                            "oneOf": [
                                {"const": "strict", "title": "Strict mode"},
                                {"const": "relaxed", "title": "Relaxed mode"},
                            ],
                        }
                    },
                },
            },
        )
        response = (reply or {}).get("result") or {}
        action = response.get("action", "")
        mode = (response.get("content") or {}).get("mode", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"{action}:{mode}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission-double":
        # Two questions outstanding at once. Only one can be answered at a time,
        # so the first must be closed by the client rather than left unanswered.
        first = ask_permission("call_a")
        second = ask_permission("call_b")
        outcomes = {}
        while len(outcomes) < 2:
            message = read_message()
            if message is None:
                break
            if message.get("id") in (first, second):
                outcomes[message["id"]] = ((message.get("result") or {}).get("outcome") or {})
            else:
                handle(message)
        summary = "a=%s;b=%s" % (
            outcome_summary(outcomes.get(first)),
            outcome_summary(outcomes.get(second)),
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "permissions:" + summary},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission-allowonly":
        # An agent that advertises an allow option but no reject option. Refusing
        # must never transmit that allow id back, because the agent would treat it
        # as approval and run the tool the user just denied.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_perm",
                "name": "write_file",
                "title": "Write notes.txt",
                "kind": "edit",
                "status": "pending",
            }
        )
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {"toolCallId": "call_perm", "title": "Write notes.txt", "kind": "edit"},
                "options": [
                    {"optionId": "allow-once", "name": "Allow once", "kind": "allow_once"},
                    {"optionId": "allow-always", "name": "Always allow", "kind": "allow_always"},
                ],
            },
        )
        outcome = ((response or {}).get("result") or {}).get("outcome") or {}
        # "cancelled" (no optionId at all) is the safe refusal; anything naming an
        # allow option means the agent would execute the denied tool.
        summary = outcome.get("optionId") or ("cancelled" if outcome.get("outcome") == "cancelled" else "unknown")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"refusal:{summary}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "permission-alwaysonly":
        # An agent that advertises only the "always" kinds. A plain Allow has no
        # allow_once to send, so the client must still transmit an allow option
        # instead of cancelling a tool the user approved.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_perm",
                "name": "write_file",
                "title": "Write notes.txt",
                "kind": "edit",
                "status": "pending",
            }
        )
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {"toolCallId": "call_perm", "title": "Write notes.txt", "kind": "edit"},
                "options": [
                    {"optionId": "allow-always", "name": "Always allow", "kind": "allow_always"},
                    {"optionId": "reject-always", "name": "Never allow", "kind": "reject_always"},
                ],
            },
        )
        outcome = ((response or {}).get("result") or {}).get("outcome") or {}
        summary = outcome.get("optionId") or ("cancelled" if outcome.get("outcome") == "cancelled" else "unknown")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": f"approval:{summary}"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "fs":
        read_path = ""
        write_path = ""
        for token in text.split():
            if token.startswith("READPATH:"):
                read_path = token.split(":", 1)[1]
            if token.startswith("WRITEPATH:"):
                write_path = token.split(":", 1)[1]
        read = call_client(
            "fs/read_text_file",
            {"sessionId": SESSION_ID, "path": read_path},
        )
        content = ((read or {}).get("result") or {}).get("content", "")
        call_client(
            "fs/write_text_file",
            {"sessionId": SESSION_ID, "path": write_path, "content": "from-agent:" + content},
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "wrote"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "read-pagination":
        read_path = ""
        for token in text.split():
            if token.startswith("READPATH:"):
                read_path = token.split(":", 1)[1]
        read = call_client(
            "fs/read_text_file",
            {"sessionId": SESSION_ID, "path": read_path, "line": 1, "limit": 2},
        )
        content = ((read or {}).get("result") or {}).get("content", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": content},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "plan":
        written = call_client(
            "write_plan_file",
            {"sessionId": SESSION_ID, "content": "# Plan\n\n1. Inspect the code\n2. Change it\n"},
        )
        path = ((written or {}).get("result") or {}).get("path", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "plan:" + path},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "suggest":
        call_client(
            "suggest",
            {
                "sessionId": SESSION_ID,
                "suggestion": "Use std::string_view here instead of a const reference",
                "path": "src/main.cpp",
                "line": 7,
            },
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "suggested"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "tool-question":
        # An agent-side question tool, shaped like Claude Code/OpenCode
        # (questions[] with option objects). The client should surface the
        # same question card as _kateai/ask_user.
        global TOOL_QUESTION_COUNT
        TOOL_QUESTION_COUNT += 1
        if TOOL_QUESTION_COUNT == 1:
            session_update(
                {
                    "sessionUpdate": "tool_call",
                    "toolCallId": "tool-question-1",
                    "title": "Ask a question",
                    "kind": "other",
                    "rawInput": {
                        "questions": [
                            {
                                "question": "Which strategy should I use?",
                                "options": [
                                    {"label": "conservative", "description": "small steps"},
                                    {"label": "balanced", "description": "normal pace"},
                                ],
                            }
                        ]
                    },
                }
            )
            session_update(
                {
                    "sessionUpdate": "tool_call_update",
                    "toolCallId": "tool-question-1",
                    "status": "completed",
                    "rawOutput": "waiting for the user",
                }
            )
        else:
            session_update(
                {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": "answer:" + text},
                }
            )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "tool-suggestion":
        # A suggestion tool that uses text/file_path/start_line rather than
        # Kate's own suggestion/path/line names.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "tool-suggestion-1",
                "title": "Suggest an improvement",
                "kind": "other",
                "rawInput": {
                    "text": "Use std::string_view here",
                    "file_path": "src/main.cpp",
                    "start_line": 7,
                },
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "tool-suggestion-1",
                "status": "completed",
                "content": {"type": "text", "text": "posted"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "ask_user":
        # Kate's ask-user extension: the RPC blocks until the client replies
        # with the user's answer, and the agent echoes it back.
        reply = call_client(
            "_kateai/ask_user",
            {
                "sessionId": SESSION_ID,
                "question": "Rewrite the file, or patch it in place?",
                "options": ["Rewrite", "Patch"],
                "allow_freeform": True,
            },
        )
        answer = ((reply or {}).get("result") or {}).get("answer", "")
        cancelled = ((reply or {}).get("result") or {}).get("cancelled", False)
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {
                    "type": "text",
                    "text": ("cancelled" if cancelled else "answer:" + answer),
                },
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "elicitation-multiselect":
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Select features",
            "requestedSchema": {"type": "object", "required": ["features"], "properties": {
                "features": {"type": "array", "title": "Features", "minItems": 2, "maxItems": 2,
                             "items": {"anyOf": [{"const": "alpha", "title": "Alpha"},
                                                   {"const": "beta", "title": "Beta"},
                                                   {"const": "gamma", "title": "Gamma"}]}},
                "extras": {"type": "array", "title": "Extras", "items": {"type": "string", "enum": ["x", "y"]}}}}})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response, sort_keys=True)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "elicitation-single-boolean":
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Proceed?",
            "requestedSchema": {"type": "object", "required": ["approved"], "properties": {"approved": {"type": "boolean", "title": "Approve?"}}}})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response, sort_keys=True)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO in ("elicitation-empty", "elicitation-unsupported"):
        schema = {"type": "object", "properties": {}}
        if SCENARIO == "elicitation-unsupported":
            schema = {"type": "object", "required": ["items"], "properties": {"items": {"type": "array"}}}
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Proceed?", "requestedSchema": schema})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response, sort_keys=True)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "codex-multiple-elicitation":
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Codex needs input",
            "_meta": {"codex": {}}, "requestedSchema": {"type": "object", "required": ["first", "second"], "properties": {
                "first": {"type": "string", "title": "Choose a strategy", "_meta": {"codex": {"isSecret": True}}, "oneOf": [
                    {"const": "safe", "title": "Safe"}, {"const": "None of the above", "title": "None of the above"}]},
                "first_note": {"type": "string", "title": "Additional answer", "_meta": {"codex": {"role": "user_note", "questionId": "first"}}},
                "second": {"type": "string", "title": "Choose an output", "oneOf": [
                    {"const": "text", "title": "Text"}, {"const": "json", "title": "JSON"}]}}}})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response, sort_keys=True)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "elicitation-exact-text":
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Enter text",
            "requestedSchema": {"type": "object", "required": ["empty", "exact"], "properties": {
                "empty": {"type": "string"}, "exact": {"type": "string"}, "unsupported": {"type": "object"}}}})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "elicitation-multiple":
        reply = call_client("elicitation/create", {"sessionId": SESSION_ID, "mode": "form", "message": "Configure the run",
            "requestedSchema": {"type": "object", "required": ["strategy", "approved", "retries"], "properties": {
                "strategy": {"type": "string", "title": "Strategy", "oneOf": [
                    {"const": "safe", "title": "Conservative"}, {"const": "fast", "title": "Fast"}]},
                "approved": {"type": "boolean", "title": "Approve?"},
                "retries": {"type": "integer", "title": "Retry count", "minimum": 1, "maximum": 3},
                "comment": {"type": "string", "title": "Optional comment"}}}})
        response = ((reply or {}).get("result") or {})
        session_update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": json.dumps(response, sort_keys=True)}})
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO in ("elicitation", "codex-elicitation", "codex-background-question"):
        # ACP v2 elicitation: the response uses {action, content}, not Kate's
        # extension shape.
        codex = SCENARIO != "elicitation"
        background = SCENARIO == "codex-background-question"
        field = "question_0" if codex else "strategy"
        question = "Which strategy should I use?"
        labels = ["conservative", "balanced"]
        property_schema = {"type": "string"}
        schema = {"type": "object", "properties": {field: property_schema}}
        request = {
            "sessionId": SESSION_ID,
            "mode": "form",
            "message": question,
            "requestedSchema": schema,
        }
        if codex:
            request["message"] = "Codex keeps working while you answer. Your answer continues the conversation."
            request["_meta"] = {"codex": {"delivery": "async"}}
            property_schema["title"] = question
            property_schema["oneOf"] = [{"const": label, "title": label} for label in labels]
            property_schema["oneOf"].append({"const": "None of the above", "title": "None of the above"})
            schema["properties"]["question_0_note"] = {
                "type": "string",
                "title": "Additional answer or note",
                "_meta": {"codex": {"role": "user_note", "questionId": field}},
            }
        else:
            request["message"] = "Pick one of the options."
            property_schema["title"] = question
            property_schema["enum"] = labels
            schema["required"] = [field]
            schema["properties"]["annotation"] = {"type": "string", "title": "Annotation"}
        if background:
            call_client(
                "_kateai/suggest",
                {
                    "sessionId": SESSION_ID,
                    "message": "A suggestion is ready for review.",
                    "suggestions": [
                        {"text": "Use the existing helper.", "file_path": "src/main.cpp", "start_line": "7"},
                    ],
                },
            )
            question_id = request_no_wait("elicitation/create", request)
            approval = call_client(
                "session/request_permission",
                {
                    "sessionId": SESSION_ID,
                    "toolCall": {"toolCallId": "read-context", "title": "Read context", "kind": "read"},
                    "options": [
                        {"optionId": "allow", "name": "Allow once", "kind": "allow_once"},
                        {"optionId": "reject", "name": "Reject", "kind": "reject_once"},
                    ],
                },
            )
            outcome = ((approval or {}).get("result") or {}).get("outcome") or {}
            if outcome.get("optionId") != "allow":
                error(request_id, "Expected the approval to complete while the question is open")
                return
            result(request_id, {"stopReason": "end_turn"})
            reply = wait_for_client_reply(question_id)
        else:
            reply = call_client("elicitation/create", request)
        response = ((reply or {}).get("result") or {})
        action = response.get("action", "")
        content = response.get("content") or {}
        strategy = content.get(field, "")
        reply_text = "%s:%s" % (action, strategy)
        if background:
            reply_text += ":" + content.get("question_0_note", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": reply_text},
            }
        )
        if not background:
            result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "todo":
        call_client(
            "_kateai/todo_write",
            {
                "sessionId": SESSION_ID,
                "todos": [
                    {"content": "step one", "status": "completed"},
                    {"content": "step two", "status": "in_progress"},
                ],
            },
        )
        read = call_client("_kateai/todo_read", {"sessionId": SESSION_ID})
        content = ((read or {}).get("result") or {}).get("content", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "todo:" + content.replace("\n", "|")},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "lsp-symbols":
        reply = call_client(
            "_kateai/lsp_symbols", {"sessionId": SESSION_ID, "path": "src/main.cpp"}
        )
        if reply is None or "error" in reply:
            body = "lsp-unavailable"
        else:
            body = "lsp:" + ((reply.get("result") or {}).get("content", "")).replace("\n", "|")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": body},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "title-update":
        # A tool call whose only later update is a new title: the card header
        # must follow it (toolDetailsChanged), and the call then completes.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_title",
                "name": "bash",
                "kind": "execute",
                "title": "Starting",
                "status": "in_progress",
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_title",
                "title": "Running the full test suite",
                "status": "in_progress",
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_title",
                "status": "completed",
                "content": [{"type": "text", "text": "title-done"}],
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "apply-patch":
        # A multi-file unified diff in a text content block: Kate must parse
        # it into per-file diffs for the card.
        patch = (
            "--- a/src/a.cpp\n+++ b/src/a.cpp\n@@ -1,2 +1,2 @@\n-old\n+new\n"
            "--- a/src/b.cpp\n+++ b/src/b.cpp\n@@ -5,1 +5,1 @@\n-x\n+y\n"
        )
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_patch",
                "name": "apply_patch",
                "kind": "edit",
                "title": "Apply patch",
                "status": "in_progress",
                "content": [{"type": "text", "text": patch}],
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_patch",
                "status": "completed",
                "content": [{"type": "text", "text": "patched"}],
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "quoted":
        created = call_client(
            "terminal/create",
            {
                "sessionId": SESSION_ID,
                "command": "/bin/bash -c 'printf %s quoted-ok'",
            },
        )
        terminal_id = ((created or {}).get("result") or {}).get("terminalId")
        call_client("terminal/wait_for_exit", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        output = call_client("terminal/output", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        call_client("terminal/release", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        body = ((output or {}).get("result") or {}).get("output", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": body.strip()},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "terminal-card":
        # A command the agent runs in a terminal it created, announced inside its
        # tool call the way the spec describes. Kate shows the terminal's output
        # in that tool card while the command runs.
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_term",
                "title": "Run the probe",
                "kind": "execute",
                "status": "pending",
                "rawInput": {"command": "probe"},
            }
        )
        created = call_client(
            "terminal/create",
            {
                "sessionId": SESSION_ID,
                "command": "python3",
                "args": ["-c", "print('term-card-out')"],
            },
        )
        terminal_id = ((created or {}).get("result") or {}).get("terminalId")
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_term",
                "status": "in_progress",
                "content": [{"type": "terminal", "terminalId": terminal_id}],
            }
        )
        call_client("terminal/wait_for_exit", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_term",
                "status": "completed",
                "content": [{"type": "terminal", "terminalId": terminal_id}],
            }
        )
        call_client("terminal/release", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "terminal-done"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "late-diff":
        # The diff arrives in a tool_call_update, not in the tool_call that
        # announced the edit. Kate must show it on the card once it arrives.
        path = ""
        for token in user_text.split():
            if token.startswith("EDITPATH:"):
                path = token.split(":", 1)[1]
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_late",
                "title": "Edit notes.txt",
                "kind": "edit",
                "status": "pending",
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_late",
                "status": "in_progress",
                "content": [{"type": "diff", "path": path, "oldText": "old", "newText": "new"}],
            }
        )
        session_update(
            {
                "sessionUpdate": "tool_call_update",
                "toolCallId": "call_late",
                "status": "completed",
            }
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "late-ok"},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "bare-permission":
        # The permission request names the tool call and nothing else, which
        # the spec allows. Kate must keep the identity and the diff that the
        # tool_call announced, not treat the call as an unnamed "tool".
        path = ""
        for token in user_text.split():
            if token.startswith("EDITPATH:"):
                path = token.split(":", 1)[1]
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_bare",
                "title": "Edit notes.txt",
                "kind": "edit",
                "status": "pending",
                "locations": [{"path": path}],
                "rawInput": {"file_path": path, "old_string": "old", "new_string": "new"},
            }
        )
        permission = request_no_wait(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {"toolCallId": "call_bare"},
                "options": [
                    {"optionId": "allow-once", "name": "Allow once", "kind": "allow_once"},
                    {"optionId": "reject-once", "name": "Reject", "kind": "reject_once"},
                ],
            },
        )
        outcome = None
        while True:
            message = read_message()
            if message is None:
                return
            if message.get("id") == permission:
                outcome = (message.get("result") or {}).get("outcome") or {}
                break
            handle(message)
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "outcome:" + outcome_summary(outcome)},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "terminal":
        created = call_client(
            "terminal/create",
            {
                "sessionId": SESSION_ID,
                "command": "python3",
                "args": ["-c", "print('hello-term')"],
            },
        )
        terminal_id = ((created or {}).get("result") or {}).get("terminalId")
        call_client("terminal/wait_for_exit", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        output = call_client("terminal/output", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        call_client("terminal/release", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        body = ((output or {}).get("result") or {}).get("output", "")
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": body.strip()},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "fs-approved":
        # A well-behaved agent: announce the edit, ask permission, then write.
        # The approval covers the matching fs/write_text_file, so the write must
        # not be parked for a second question.
        path = ""
        for token in text.split():
            if token.startswith("WRITEPATH:"):
                path = token.split(":", 1)[1]
        session_update(
            {
                "sessionUpdate": "tool_call",
                "toolCallId": "call_fs",
                "title": "Write out.txt",
                "kind": "edit",
                "status": "pending",
                "locations": [{"path": path}],
                "rawInput": {"path": path, "content": "approved write"},
            }
        )
        response = call_client(
            "session/request_permission",
            {
                "sessionId": SESSION_ID,
                "toolCall": {"toolCallId": "call_fs", "title": "Write out.txt", "kind": "edit"},
                "options": [
                    {"optionId": "allow-once", "name": "Allow once", "kind": "allow_once"},
                    {"optionId": "reject-once", "name": "Reject", "kind": "reject_once"},
                ],
            },
        )
        option = (((response or {}).get("result") or {}).get("outcome") or {}).get("optionId")
        call_client(
            "fs/write_text_file",
            {"sessionId": SESSION_ID, "path": path, "content": "approved write"},
        )
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "fs-approved:" + str(option)},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "terminal-tree":
        # A shell that backgrounds a child and waits. terminal/kill must take
        # down the whole process group, not just the shell. The child's pid is
        # reported so the test can check it is gone.
        created = call_client(
            "terminal/create",
            {
                "sessionId": SESSION_ID,
                "command": "sh",
                "args": ["-c", "sleep 60 & echo $!; wait"],
            },
        )
        terminal_id = ((created or {}).get("result") or {}).get("terminalId")
        pid = ""
        for _ in range(50):
            output = call_client(
                "terminal/output", {"sessionId": SESSION_ID, "terminalId": terminal_id}
            )
            pid = ((output or {}).get("result") or {}).get("output", "").strip()
            if pid:
                break
            time.sleep(0.1)
        call_client("terminal/kill", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        call_client(
            "terminal/wait_for_exit", {"sessionId": SESSION_ID, "terminalId": terminal_id}
        )
        call_client("terminal/release", {"sessionId": SESSION_ID, "terminalId": terminal_id})
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "pid:" + pid},
            }
        )
        result(request_id, {"stopReason": "end_turn"})
        return

    if SCENARIO == "cancel":
        session_update(
            {
                "sessionUpdate": "agent_message_chunk",
                "content": {"type": "text", "text": "before-cancel"},
            }
        )
        while True:
            message = read_message()
            if message is None:
                return
            if message.get("method") == "session/cancel":
                result(request_id, {"stopReason": "cancelled"})
                return
            handle(message)

    session_update(
        {
            "sessionUpdate": "agent_thought_chunk",
            "content": {"type": "text", "text": "thinking..."},
        }
    )
    session_update(
        {
            "sessionUpdate": "plan",
            "entries": [
                # The ACP spec form: content is an array of content blocks.
                {"content": [{"type": "text", "text": "Look around"}], "priority": "high", "status": "completed"},
                # "in-progress" hyphenated spelling some agents send.
                {"content": [{"type": "text", "text": "Fix the bug"}], "status": "in-progress"},
                # The shorthand form: a bare string plus another status spelling.
                {"content": "Tell the user", "status": "started"},
                # An entry with no text at all: it must be skipped, not rendered.
                {"content": [], "status": "pending"},
            ],
        }
    )
    session_update(
        {
            "sessionUpdate": "tool_call",
            "toolCallId": "call_ls",
            "name": "list_dir",
            "title": "List workspace",
            "kind": "read",
            "status": "pending",
        }
    )
    session_update(
        {
            "sessionUpdate": "tool_call_update",
            "toolCallId": "call_ls",
            "status": "completed",
            "content": [{"type": "content", "content": {"type": "text", "text": "ok"}}],
        }
    )
    session_update(
        {
            "sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": "hello "},
        }
    )
    session_update(
        {
            "sessionUpdate": "agent_message_chunk",
            "content": {"type": "text", "text": user_text.strip()},
        }
    )
    result(request_id, {"stopReason": "end_turn"})


def handle(message):
    global CURRENT_MODEL, CURRENT_EFFORT, CURRENT_MODE, AUTHENTICATED
    global AUTH_METHOD_SEEN, AUTH_API_KEY_SEEN, SYSTEM_PROMPT_APPEND_SEEN
    method = message.get("method")
    request_id = message.get("id")
    params = message.get("params") or {}

    if method == "initialize":
        agent_capabilities = {
            "loadSession": True,
            "promptCapabilities": {"embeddedContext": True},
            "sessionCapabilities": {"resume": {}, "close": {}},
        }
        auth_methods = []
        if SCENARIO == "codex-options":
            agent_capabilities["sessionCapabilities"]["options"] = {}
            auth_methods = [{"id": "chat-gpt", "name": "ChatGPT"}]
        if SCENARIO == "commands":
            # v2-draft capability advertised by the commands scenario.
            agent_capabilities["elicitation"] = {}
        if SCENARIO == "agy-protocol":
            agent_capabilities["_meta"] = {
                "antigravity": {"tier": True, "systemPrompt": {"append": True}}
            }
            auth_methods = [
                {"id": "oauth-personal", "name": "Log in with Google"},
                {"id": "oauth-business", "name": "Log in with Gemini Enterprise"},
                {"id": "gemini-api-key", "name": "Gemini API key"},
                {"id": "agent-platform", "name": "Vertex AI"},
            ]
        result(
            request_id,
            {
                "protocolVersion": 1,
                "agentCapabilities": agent_capabilities,
                "agentInfo": {"name": "mock-acp", "title": "Mock ACP", "version": "1"},
                "authMethods": auth_methods,
            },
        )
    elif method == "session/options" and SCENARIO == "codex-options":
        cwd = params.get("cwd")
        if not isinstance(cwd, str) or not cwd.startswith("/"):
            error(request_id, "Expected an absolute cwd", -32602)
            return
        models = model_config("gpt-6.2-sol")
        models["options"] = [
            {"value": "gpt-6.2-sol", "name": "GPT-6.2 Sol"},
            {"value": "gpt-6.2-astra", "name": "GPT-6.2 Astra"},
        ]
        result(request_id, {"configOptions": full_options(models, "medium")})
    elif SCENARIO == "codex-options" and method in ("authenticate", "session/new"):
        error(request_id, "Discovery must not authenticate or create a session", -32000)
    elif method == "authenticate":
        AUTH_METHOD_SEEN = params.get("methodId")
        AUTH_API_KEY_SEEN = (params.get("_meta") or {}).get("apiKey")
        if SCENARIO == "agy-protocol" and AUTH_METHOD_SEEN == "gemini-api-key" and not AUTH_API_KEY_SEEN:
            error(request_id, "GEMINI_API_KEY is not set; pass an API key in _meta.apiKey", -32602)
            return
        AUTHENTICATED = True
        result(request_id, {})
    elif method == "session/new":
        # Strict like the real agents: opencode answers a non-absolute cwd
        # with "Invalid params: cwd must be an absolute path".
        cwd = params.get("cwd")
        if not isinstance(cwd, str) or not cwd.startswith("/"):
            error(request_id, "Invalid params: cwd must be an absolute path: %s" % cwd, -32602)
        elif SCENARIO == "agy-protocol":
            if not AUTHENTICATED:
                error(request_id, "Authentication required", -32000)
                return
            meta = params.get("_meta") or {}
            SYSTEM_PROMPT_APPEND_SEEN = (meta.get("systemPrompt") or {}).get("append")
            agy_opts = [
                {
                    "id": "model",
                    "name": "Model",
                    "category": "model",
                    "type": "select",
                    "currentValue": "gemini-3.1-pro",
                    "options": [
                        {"value": "gemini-4-neon", "name": "Gemini 4 Neon"},
                        {"value": "gemini-3.1-pro", "name": "Gemini 3.1 Pro"},
                    ],
                },
                {
                    "id": "thought_level",
                    "name": "Thinking Level",
                    "category": "thought_level",
                    "type": "select",
                    "currentValue": "low",
                    "options": [
                        {"value": "low", "name": "Low"},
                        {"value": "high", "name": "High"},
                    ],
                },
                {
                    "id": "mode",
                    "name": "Mode",
                    "category": "mode",
                    "type": "select",
                    "currentValue": CURRENT_MODE,
                    "options": [
                        {"value": "default", "name": "Default"},
                        {"value": "accept-edits", "name": "Accept edits"},
                        {"value": "plan", "name": "Plan"},
                    ],
                },
            ]
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "modes": {
                        "currentModeId": CURRENT_MODE,
                        "availableModes": [
                            {"id": "default", "name": "Default"},
                            {"id": "accept-edits", "name": "Accept edits"},
                            {"id": "plan", "name": "Plan"},
                        ],
                    },
                    "configOptions": agy_opts,
                },
            )
        elif SCENARIO == "models":
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "configOptions": [model_config(CURRENT_MODEL), mode_config()],
                    # Older clients read this. Kate must prefer configOptions.
                    "models": {
                        "currentModelId": "stale-model",
                        "availableModels": [{"modelId": "stale-model", "name": "Stale"}],
                    },
                },
            )
        elif SCENARIO == "legacy-models":
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "models": {
                        "currentModelId": "gemini-2.5-pro",
                        "availableModels": [
                            {"modelId": "gemini-2.5-pro", "name": "Gemini 2.5 Pro"},
                            {"modelId": "gemini-2.5-flash", "name": "Gemini 2.5 Flash"},
                        ],
                    },
                },
            )
        elif SCENARIO in ("effort", "effort-drift", "mistral-thinking"):
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "configOptions": full_options(model_config(CURRENT_MODEL), CURRENT_EFFORT),
                },
            )
        elif SCENARIO == "model-drift":
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "configOptions": [drift_model_config("glm-5-3"), mode_config()],
                },
            )
        elif SCENARIO == "error-details":
            # MiniMax Code answers with a generic message and puts the actual
            # explanation in error.data.details; a client that only reads the
            # message shows "Internal error" and nothing actionable.
            error(
                request_id,
                "Internal error",
                -32603,
                {"details": "The OAuth credential file permissions are not private."},
            )
        elif SCENARIO == "commands":
            # Advertises slash commands and the v2-draft elicitation capability.
            result(request_id, {"sessionId": SESSION_ID})
            # The protocol-defined form: a session/update variant, not a
            # top-level notification.
            session_update(
                {
                    "sessionUpdate": "available_commands_update",
                    "availableCommands": [
                        {"name": "review", "description": "Review the changes"},
                        {"name": "test", "description": "Run the tests"},
                    ],
                },
            )
        elif SCENARIO == "commands_setup":
            # ACP v2 lets setup responses advertise the initial command list;
            # recent v1 agents do the same.
            result(
                request_id,
                {
                    "sessionId": SESSION_ID,
                    "availableCommands": [
                        {"name": "review", "description": "Review the changes"},
                    ],
                },
            )
        else:
            result(request_id, {"sessionId": SESSION_ID})
    elif method == "session/set_config_option":
        if params.get("configId") == "mode":
            CURRENT_MODE = params.get("value") or CURRENT_MODE
            if SCENARIO == "agy-protocol":
                agy_opts = [
                    {
                        "id": "model",
                        "name": "Model",
                        "category": "model",
                        "type": "select",
                        "currentValue": "gemini-3.1-pro",
                        "options": [
                            {"value": "gemini-4-neon", "name": "Gemini 4 Neon"},
                            {"value": "gemini-3.1-pro", "name": "Gemini 3.1 Pro"},
                        ],
                    },
                    {
                        "id": "mode",
                        "name": "Mode",
                        "category": "mode",
                        "type": "select",
                        "currentValue": CURRENT_MODE,
                        "options": [
                            {"value": "default", "name": "Default"},
                            {"value": "accept-edits", "name": "Accept edits"},
                            {"value": "plan", "name": "Plan"},
                        ],
                    },
                ]
                session_update({"sessionUpdate": "current_mode_update", "currentModeId": CURRENT_MODE})
                result(request_id, {"configOptions": agy_opts})
                return
        elif params.get("configId") == EFFORT_CONFIG_ID:
            CURRENT_EFFORT = params.get("value") or CURRENT_EFFORT
        else:
            CURRENT_MODEL = params.get("value") or CURRENT_MODEL
        model = (
            drift_model_config(CURRENT_MODEL)
            if SCENARIO == "model-drift"
            else model_config(CURRENT_MODEL, extra=True)
        )
        options = full_options(model, CURRENT_EFFORT)
        session_update({"sessionUpdate": "config_option_update", "configOptions": options})
        result(request_id, {"configOptions": options})
    elif method == "session/set_mode":
        CURRENT_MODE = params.get("modeId") or CURRENT_MODE
        session_update({"sessionUpdate": "current_mode_update", "currentModeId": CURRENT_MODE})
        result(request_id, {})
    elif method == "session/set_model":
        result(request_id, {})
    elif method == "session/resume":
        if SCENARIO == "agy-resume-suggests-load":
            sid = params.get("sessionId") or "unknown"
            error(request_id, f"Failed to read session {sid}; retry, or load it with session/load", -32603)
        else:
            result(request_id, {})
    elif method == "session/load":
        result(request_id, {})
    elif method == "session/close":
        result(request_id, {})
    elif method == "session/prompt":
        handle_prompt(request_id, params)
    elif method == "session/cancel":
        if SCENARIO == "subagent-sessions" and params.get("sessionId") == "reviewer":
            session_update({"sessionUpdate": "subagent_update", "sessionId": "reviewer",
                            "state": {"state": "idle", "stopReason": "cancelled"}})
            session_update({"sessionUpdate": "session_message", "messageId": "report", "senderSessionId": "scout",
                            "recipientSessionId": SESSION_ID, "content": [{"type": "text", "text": "Scout final"}]}, "scout")
            session_update({"sessionUpdate": "session_message_chunk",
                            "content": {"type": "text", "text": " report."}}, "scout")
            session_update({"sessionUpdate": "subagent_update", "sessionId": "scout",
                            "state": {"state": "idle", "stopReason": "end_turn"}})
        return
    else:
        if request_id is not None:
            error(request_id, f"Unknown method: {method}", -32601)


def main():
    while True:
        message = read_message()
        if message is None:
            return 0
        handle(message)


if __name__ == "__main__":
    sys.exit(main() or 0)
