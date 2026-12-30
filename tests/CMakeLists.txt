# Absolute path to python3, resolved at configure time so tests can spawn it
# even when PATH is rewritten (Craft's craftenv.sh on macOS/Windows CI).
if(Python3_Interpreter_FOUND)
    # Escape backslashes so a Windows path survives the C++ string literal
    # (raw backslashes would be misread as escape sequences).
    set(KATEAI_PYTHON3 "${Python3_EXECUTABLE}")
    string(REPLACE "\\" "\\\\" KATEAI_PYTHON3 "${KATEAI_PYTHON3}")
    add_compile_definitions(KATEAI_PYTHON3="${KATEAI_PYTHON3}")
endif()

function(kateai_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE kateai_core Qt6::Test)
    # Tests that drive a mock agent/server locate `tests/...` relative to the
    # current directory. Pin it to the source tree so an out-of-tree build (for
    # example /tmp/build) runs the same way as ./build.
    add_test(NAME ${name} COMMAND ${name}
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endfunction()

kateai_test(test_sandbox)
kateai_test(test_permissions)
# The settings page is part of kateai_core, so the test only adds itself.
add_executable(test_configpage test_configpage.cpp ../src/configpage.cpp ../src/plugin.cpp
    ../src/kateaicommand.cpp ../src/pluginview.cpp ../src/editorassist.cpp
    ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp
    ../src/subtaskdock.cpp ../src/suggestionwidget.cpp ../src/questionwidget.cpp
    ../src/todowidget.cpp ../src/edittracker.cpp ../src/turnstatus.cpp
    ../src/chattheme.cpp ../src/transcriptlayout.cpp)
target_link_libraries(test_configpage PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_configpage PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_configpage COMMAND test_configpage -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

kateai_test(test_settings)
kateai_test(test_configmigration)
kateai_test(test_credentials)

# These three all read and write the shared test-mode KConfig and credential
# file. Running them in parallel made a save/load round-trip observe another
# test's write, so serialize just this group.
set_tests_properties(test_settings test_configmigration test_credentials
                     PROPERTIES RESOURCE_LOCK kateai_test_credentials_config)
kateai_test(test_llmparse)
kateai_test(test_session)
kateai_test(test_memory_budget)
kateai_test(test_retry)
kateai_test(test_agentparity)
kateai_test(test_checkpoints)
kateai_test(test_multiagent)
kateai_test(test_websearch)
kateai_test(test_contextmanager)
kateai_test(test_providers)
kateai_test(test_tlspolicy)
kateai_test(test_rules)
kateai_test(test_transcriptlayout)
kateai_test(test_transcriptvirtualizer)
set_tests_properties(test_transcriptvirtualizer PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
kateai_test(test_modes)
kateai_test(test_orchestration)
add_executable(test_orchestrationflow test_orchestrationflow.cpp)
target_link_libraries(test_orchestrationflow PRIVATE kateai_core Qt6::Test)
add_test(NAME test_orchestrationflow COMMAND test_orchestrationflow
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

kateai_test(test_toolalias)
kateai_test(test_acpparsing)
kateai_test(test_acpstreaming)
kateai_test(test_modetools)
kateai_test(test_harness_foundation)
kateai_test(test_harness_models)
kateai_test(test_harness_prompt)
kateai_test(test_harness_context)
kateai_test(test_harness_memory)
kateai_test(test_harness_registry)
kateai_test(test_harness_skills)
kateai_test(test_skilltool)
kateai_test(test_harness_events)
kateai_test(test_worktree)
# The inspector is a widget; it lives next to the chat panel, not in core.
add_executable(test_inspector test_inspector.cpp ../src/inspectorpanel.cpp)
target_link_libraries(test_inspector PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_inspector COMMAND test_inspector -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
kateai_test(test_harness_middleware)
kateai_test(test_harness_checks)
kateai_test(test_harness_policy)
kateai_test(test_harness_hooks)
kateai_test(test_harness_cost)
kateai_test(test_harness_telemetry)
add_executable(test_headless_args test_headless_args.cpp ../src/headless/args.cpp)
target_link_libraries(test_headless_args PRIVATE kateai_core Qt6::Test)
add_test(NAME test_headless_args COMMAND test_headless_args
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
kateai_test(test_acpserver)
add_executable(test_headless_cli test_headless_cli.cpp)
target_link_libraries(test_headless_cli PRIVATE kateai_core Qt6::Test)
target_compile_definitions(test_headless_cli PRIVATE
    KATEAI_HEADLESS_BIN="$<TARGET_FILE:kateai-headless>")
add_dependencies(test_headless_cli kateai-headless)
add_test(NAME test_headless_cli COMMAND test_headless_cli
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
add_executable(test_harness_verification test_harness_verification.cpp)
target_link_libraries(test_harness_verification PRIVATE kateai_core Qt6::Test)
add_test(NAME test_harness_verification
         COMMAND test_harness_verification -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
kateai_test(test_sessionstore)
kateai_test(test_sessionrecovery)
kateai_test(test_processenv)
kateai_test(test_acpclientmethods)
kateai_test(test_projectgraph)
# KTextEditor's editor singleton (reached through DiskDocumentBridge) needs a
# QGuiApplication, so this runs offscreen like the other editor-facing suites.
add_executable(test_lsp test_lsp.cpp)
target_link_libraries(test_lsp PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_lsp COMMAND test_lsp -platform offscreen)

add_executable(test_debug test_debug.cpp)
target_link_libraries(test_debug PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_debug COMMAND test_debug -platform offscreen)
# The requestable half of the in-editor completions: prompt building, staleness,
# budget, response parsing. The HTTP cases talk to an in-process mock server on
# the loopback interface, so no GUI and no provider are needed.
kateai_test(test_completionengine)

# Diff hunk parsing and the MovingCursor anchoring of agent-edited line ranges.
# MovingCursors need a real KTextEditor document, so this runs offscreen like
# the other editor-facing suites.
add_executable(test_editranges test_editranges.cpp)
target_link_libraries(test_editranges PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_editranges COMMAND test_editranges -platform offscreen)

# Creates real KTextEditor documents, which needs the full editor part (and
# its widget machinery), so it runs offscreen like the other GUI suites.
add_executable(test_documentbridge test_documentbridge.cpp)
target_link_libraries(test_documentbridge PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_documentbridge COMMAND test_documentbridge -platform offscreen)

# Renders through QTextDocument, which needs a QGuiApplication.
add_executable(test_codehighlight test_codehighlight.cpp)
target_link_libraries(test_codehighlight PRIVATE kateai_core Qt6::Test)
add_test(NAME test_codehighlight COMMAND test_codehighlight -platform offscreen)

# Drives a real AgentLoop against a mock LLM, so it needs an event loop.
add_executable(test_subtaskparallel test_subtaskparallel.cpp)
target_link_libraries(test_subtaskparallel PRIVATE kateai_core Qt6::Test)
add_test(NAME test_subtaskparallel
         COMMAND test_subtaskparallel -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Drives a real stdio MCP server, so it needs a QCoreApplication event loop.
add_executable(test_mcpintegration test_mcpintegration.cpp)
target_link_libraries(test_mcpintegration PRIVATE kateai_core Qt6::Test)
add_test(NAME test_mcpintegration
         COMMAND test_mcpintegration -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Drives a mock ACP agent over stdio JSON-RPC.
add_executable(test_acpclient test_acpclient.cpp)
target_link_libraries(test_acpclient PRIVATE kateai_core Qt6::Test)
add_test(NAME test_acpclient
         COMMAND test_acpclient -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The question tool: the loop must pause on a question and resume from the
# answer. Needs the same mock-endpoint harness as the sub-agent test.
add_executable(test_questionflow test_questionflow.cpp)
target_link_libraries(test_questionflow PRIVATE kateai_core Qt6::Test)
add_test(NAME test_questionflow
         COMMAND test_questionflow -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Two-model planner/executor/reviewer flow against two loopback providers.


# The tool-call budget: exhausting it must still ask the model for the closing
# summary and finish the turn. Drives a real AgentLoop against an in-process
# mock LLM, so it needs an event loop.
add_executable(test_budget test_budget.cpp)
target_link_libraries(test_budget PRIVATE kateai_core Qt6::Test)
add_test(NAME test_budget COMMAND test_budget -platform offscreen)

add_executable(test_agentrecovery test_agentrecovery.cpp)
target_link_libraries(test_agentrecovery PRIVATE kateai_core Qt6::Test)
add_test(NAME test_agentrecovery COMMAND test_agentrecovery -platform offscreen)

add_executable(test_tools test_tools.cpp)
target_link_libraries(test_tools PRIVATE kateai_core Qt6::Test)
add_test(NAME test_tools COMMAND test_tools -platform offscreen)

# The suggestion tool: the arguments must reach the card the UI builds, in
# every shape a provider streams them in. Needs the same mock-endpoint harness
# as the sub-agent test.
add_executable(test_suggestflow test_suggestflow.cpp)
target_link_libraries(test_suggestflow PRIVATE kateai_core Qt6::Test)
add_test(NAME test_suggestflow
         COMMAND test_suggestflow -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Drives a QWidget queue, so it needs the Qt Widgets library and a QApplication.
# chattheme.cpp is included because the tracker paints through it, and the real
# build gets it from the kateai plugin target rather than kateai_core.
add_executable(test_edittracker test_edittracker.cpp ../src/edittracker.cpp ../src/chattheme.cpp)
target_link_libraries(test_edittracker PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_edittracker COMMAND test_edittracker -platform offscreen)

# Sub-agent cards and the intent-dock chrome they live in. subtaskwidget.cpp is
# compiled in for the same reason as edittracker.cpp above: it belongs to the
# plugin target, not to kateai_core.
add_executable(test_intentdock test_intentdock.cpp ../src/subtaskwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_intentdock PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_intentdock COMMAND test_intentdock -platform offscreen)

# The intent dock's sub-agent slot: concurrent sub-agents share one bounded
# strip as tabs over the single card on show, instead of stacking.
add_executable(test_subtaskdock test_subtaskdock.cpp ../src/subtaskdock.cpp ../src/subtaskwidget.cpp
    ../src/chattheme.cpp)
target_link_libraries(test_subtaskdock PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_subtaskdock PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_subtaskdock COMMAND test_subtaskdock -platform offscreen)

# The suggestion cards the suggest tool and the ACP client method post.
# suggestionwidget.cpp is compiled in for the same reason as subtaskwidget.cpp:
# it belongs to the plugin target rather than to kateai_core.
add_executable(test_suggestionwidget test_suggestionwidget.cpp ../src/suggestionwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_suggestionwidget PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_suggestionwidget PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_suggestionwidget COMMAND test_suggestionwidget -platform offscreen)

# The question cards the question tool puts up until the user answers.
add_executable(test_questionwidget test_questionwidget.cpp ../src/questionwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_questionwidget PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_questionwidget PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_questionwidget COMMAND test_questionwidget -platform offscreen)

# The todo list of the running turn: every step with its state glyph and the
# "done/total" counter, which must follow the plan as it advances.
add_executable(test_todowidget test_todowidget.cpp ../src/todowidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_todowidget PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_todowidget PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_todowidget COMMAND test_todowidget -platform offscreen)

# Tool-card headers and command previews, which are capped at three lines.
add_executable(test_toolcard test_toolcard.cpp ../src/toolcallwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_toolcard PRIVATE kateai_core Qt6::Test Qt6::Widgets)
add_test(NAME test_toolcard COMMAND test_toolcard -platform offscreen)

# The tool card's icons, widgets and colours are pinned to the main-branch
# design; any drift from it fails here.
add_executable(test_toolcardparity test_toolcardparity.cpp ../src/toolcallwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_toolcardparity PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_toolcardparity PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_toolcardparity COMMAND test_toolcardparity -platform offscreen)

# The OpenCode ACP agent's tool names must all resolve to proper cards:
# icons, labels, colours, detail surfaces and ACP argument shapes.
add_executable(test_opencodecards test_opencodecards.cpp ../src/toolcallwidget.cpp ../src/chattheme.cpp)
target_link_libraries(test_opencodecards PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_opencodecards PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_opencodecards COMMAND test_opencodecards -platform offscreen)

add_executable(test_promptedit test_promptedit.cpp ../src/promptedit.cpp)
target_link_libraries(test_promptedit PRIVATE kateai_core Qt6::Test)
add_test(NAME test_promptedit COMMAND test_promptedit -platform offscreen)

add_executable(test_overflow test_overflow.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_overflow PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_overflow PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_overflow
         COMMAND test_overflow -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(test_livecards test_livecards.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_livecards PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_livecards PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_livecards COMMAND test_livecards -platform offscreen)

# The stop button and the new-thread button, driven through a real AgentLoop
# against the mock LLM server. Same source list as test_livecards.
add_executable(test_stopbehavior test_stopbehavior.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_stopbehavior PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_stopbehavior PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_stopbehavior
         COMMAND test_stopbehavior -platform offscreen
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# A theme change has to reach the chat UI: the panel, the cards and the
# transcript repaint from the installed palette. Same source list as
# test_overflow, which also builds a full ChatWidget.
add_executable(test_themeapply test_themeapply.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_themeapply PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_themeapply PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_themeapply COMMAND test_themeapply -platform offscreen)

# Switching to a conversation from history rebuilds the transcript: the tool
# cards must come back with their icons, titles, colours and result boxes.
add_executable(test_historyrestore test_historyrestore.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_historyrestore PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_historyrestore PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_historyrestore COMMAND test_historyrestore -platform offscreen)

# Voice prompting: mic availability detection, DSP noise removal, HTTP/CLI
# transcription, disabled-button hover tooltip, and chat submission wiring.
add_executable(test_voiceinput test_voiceinput.cpp ../src/chatwidget.cpp ../src/inspectorpanel.cpp ../src/toolcallwidget.cpp
    ../src/promptedit.cpp ../src/permissionbar.cpp ../src/subtaskwidget.cpp ../src/subtaskdock.cpp
    ../src/suggestionwidget.cpp ../src/questionwidget.cpp ../src/todowidget.cpp ../src/edittracker.cpp
    ../src/turnstatus.cpp ../src/chattheme.cpp)
target_link_libraries(test_voiceinput PRIVATE kateai_core Qt6::Test Qt6::Widgets)
target_compile_definitions(test_voiceinput PRIVATE TRANSLATION_DOMAIN="kateai")
add_test(NAME test_voiceinput COMMAND test_voiceinput -platform offscreen)

# --- Harness eval suite -----------------------------------------------------
# The suite drives the real kateai-headless binary against a scripted provider.
# It is opt-in for CTest (a PR job can enable it); the target is always
# available for local runs:
#   cmake --build build --target harness_eval
if(Python3_Interpreter_FOUND)
    add_custom_target(harness_eval
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/evals/run.py
                --suite all --headless $<TARGET_FILE:kateai-headless>
                --output ${CMAKE_BINARY_DIR}/evals
        DEPENDS kateai-headless
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        USES_TERMINAL
        VERBATIM
    )
    if(KATEAI_ENABLE_EVALS)
        add_test(NAME harness_eval
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/evals/run.py
                         --suite smoke --headless $<TARGET_FILE:kateai-headless>
                         --output ${CMAKE_BINARY_DIR}/evals
                 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(harness_eval PROPERTIES TIMEOUT 600)
    endif()
endif()

# Give every test its own HOME, temp directory and config/cache/data roots
# inside the build tree.
#
# Several tests deliberately exercise home-path rules: the sandbox test creates
# a directory below $HOME with restricted permissions, and the settings and
# credential tests write Qt's test-mode config below $HOME. Pointed at the real
# home those tests write outside the build tree, which fails under a confined CI
# or agent sandbox and leaves stray files in the developer's config. Redirecting
# the environment keeps the code paths under test intact and makes the suite
# hermetic. Tests that already set ENVIRONMENT (a Qt platform override, for
# example) keep their entry and are merged with these.
function(kateai_isolate_test name)
    set(root "${CMAKE_BINARY_DIR}/test-home/${name}")
    get_property(existing TEST ${name} PROPERTY ENVIRONMENT)
    set(extra
        "HOME=${root}"
        "XDG_CONFIG_HOME=${root}/config"
        "XDG_CACHE_HOME=${root}/cache"
        "XDG_DATA_HOME=${root}/data"
    )
    if(existing)
        list(APPEND extra ${existing})
    endif()
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${extra}")
endfunction()

# Every test registered above runs under the isolated home. The eval suite is
# excluded: it drives the headless binary with its own workspace and does not
# touch the home directory.
get_property(_kateai_tests DIRECTORY PROPERTY TESTS)
foreach(_test IN LISTS _kateai_tests)
    if(NOT _test MATCHES "^harness_eval$")
        kateai_isolate_test(${_test})
    endif()
endforeach()
