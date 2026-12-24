set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_sources_from_current_dir(utils
  utils/agent_mutex_name.c
  utils/agent_named_pipe_name.c
  utils/arm_arch_queries.c
  utils/aux_match_opt.c
  utils/blink_time.c
  utils/centre_window.c
  utils/cmdline_arg.c
  utils/cryptoapi.c
  utils/defaults.c
  utils/dll_hijacking_protection.c
  utils/dputs.c
  utils/escape_registry_key.c
  utils/filename.c
  utils/fontspec.c
  utils/getdlgitemtext_alloc.c
  utils/get_system_dir.c
  utils/get_username.c
  utils/gui-timing.c
  utils/interprocess_mutex.c
  utils/is_console_handle.c
  utils/load_system32_dll.c
  utils/ltime.c
  utils/makedlgitemborderless.c
  utils/make_spr_sw_abort_winerror.c
  utils/message_box.c
  utils/minefield.c
  utils/open_for_write_would_lose_data.c
  utils/pgp_fingerprints_msgbox.c
  utils/platform_get_x_display.c
  utils/random.c
  utils/helper-resolve.c
  utils/launch-path.c
  utils/special-launch.c
  utils/registry.c
  utils/request_file.c
  utils/screenshot.c
  utils/security.c
  utils/shinydialogbox.c
  utils/split_into_argv.c
  utils/split_into_argv_w.c
  utils/subprocess_waiter.c
  utils/version.c
  utils/win_strerror.c
  unicode.c)
if(NOT HAVE_STRTOUMAX)
  add_sources_from_current_dir(utils utils/strtoumax.c)
endif()
add_sources_from_current_dir(eventloop
  cliloop.c handle-wait.c)
add_sources_from_current_dir(console
  select-cli.c nohelp.c console.c)
add_sources_from_current_dir(settings
  storage.c)
add_sources_from_current_dir(network
  network.c handle-socket.c named-pipe-client.c named-pipe-server.c local-proxy.c x11.c)
add_sources_from_current_dir(sshcommon
  noise.c)
add_sources_from_current_dir(sshclient
  agent-client.c gss.c sharing.c)
add_sources_from_current_dir(sftpclient
  sftp.c)
add_sources_from_current_dir(otherbackends
  serial.c)
add_sources_from_current_dir(agent
  agent-client.c)
add_sources_from_current_dir(guiterminal
  dialog.c controls.c config.c printing.c jump-list.c sizetip.c)
add_dependencies(guiterminal generated_licence_h) # dialog.c uses licence.h

# This object awkwardly needs to live in the network library as well
# as the eventloop library, in case it didn't get pulled in from the
# latter before handle-socket.c needed it.
add_library(handle-io OBJECT
  handle-io.c)
target_sources(eventloop PRIVATE $<TARGET_OBJECTS:handle-io>)
target_sources(network PRIVATE $<TARGET_OBJECTS:handle-io>)

add_library(guimisc STATIC
  select-gui.c)

add_executable(pageant
  pageant.c
  help.c
  pageant.rc)
add_dependencies(pageant generated_licence_h)
target_link_libraries(pageant
  guimisc eventloop agent network crypto utils
  ${platform_libraries})
set_target_properties(pageant PROPERTIES WIN32_EXECUTABLE ON)
installed_program(pageant)

add_sources_from_current_dir(plink no-jump-list.c nohelp.c plink.rc)
add_dependencies(plink generated_licence_h)

add_sources_from_current_dir(pscp no-jump-list.c nohelp.c pscp.rc)
add_dependencies(pscp generated_licence_h)

add_sources_from_current_dir(psftp no-jump-list.c nohelp.c psftp.rc)
add_dependencies(psftp generated_licence_h)

add_sources_from_current_dir(psocks nohelp.c)

add_executable(putty
  window.c
  putty.c
  help.c
  putty-app.c
  putty-launch.c
  putty-launch-parse.c
  putty-admission.c
  putty-prompts.c
  putty-message.c
  putty-pickers.c
  putty-clipboard.c
  putty-instance.c
  putty-tab-end.c
  ${CMAKE_SOURCE_DIR}/stubs/no-console.c
  putty.rc)
be_list(putty PuTTY SSH SERIAL OTHERBACKENDS)
add_dependencies(putty generated_licence_h)
target_compile_definitions(putty PRIVATE PUTTY_TABBED_GUI)
target_link_libraries(putty
  guiterminal guimisc eventloop sshclient otherbackends settings network crypto
  utils
  comctl32
  ${platform_libraries})
set_target_properties(putty PROPERTIES WIN32_EXECUTABLE ON)
installed_program(putty)

# The controller tests link the real app, prompts, dialogs and window glue;
# only final backend effects are supplied by the test through WinAppEffects.
get_target_property(putty_production_sources putty SOURCES)
add_executable(test_win_app ${CMAKE_SOURCE_DIR}/test/test_win_app.c
  ${CMAKE_SOURCE_DIR}/test/test_win_instance.c
  ${CMAKE_SOURCE_DIR}/test/test_launch_integration.c
  ${CMAKE_SOURCE_DIR}/test/test_pickers_clipboard.c
  ${CMAKE_SOURCE_DIR}/test/test_geometry_demo.c dialog.c ${putty_production_sources})
add_dependencies(test_win_app generated_licence_h)
target_compile_definitions(test_win_app PRIVATE PUTTY_TABBED_GUI PUTTY_INSTANCE_TEST PUTTY_PICKER_TEST)
target_link_libraries(test_win_app
  guiterminal guimisc eventloop sshclient otherbackends settings network crypto
  utils comctl32 ${platform_libraries})
add_test(NAME win_launch_integration COMMAND test_win_app --launch-integration)
set_tests_properties(win_launch_integration PROPERTIES TIMEOUT 150)
add_test(NAME win_app_controller COMMAND test_win_app)
add_test(NAME win_geometry_demo COMMAND test_win_app --geometry-demo-tests)
set_tests_properties(win_geometry_demo PROPERTIES TIMEOUT 30)
add_test(NAME win_pickers_clipboard COMMAND test_win_app --picker-clipboard-tests)
set_tests_properties(win_pickers_clipboard PROPERTIES TIMEOUT 60)
add_test(NAME win_instance_broker COMMAND test_win_app --broker-tests)
set_tests_properties(win_instance_broker PROPERTIES TIMEOUT 45)
set_tests_properties(win_app_controller PROPERTIES TIMEOUT 30)

add_executable(test_backend_end ${CMAKE_SOURCE_DIR}/test/test_backend_end.c
  ${CMAKE_SOURCE_DIR}/ssh/ssh.c ${putty_production_sources})
add_dependencies(test_backend_end generated_licence_h)
target_compile_definitions(test_backend_end PRIVATE PUTTY_TABBED_GUI TEST_SSH_END)
target_link_libraries(test_backend_end
  guiterminal guimisc eventloop sshclient otherbackends settings network crypto
  utils comctl32 ${platform_libraries})
add_test(NAME backend_end COMMAND test_backend_end)

add_executable(test_nontabbed_reconfig ${CMAKE_SOURCE_DIR}/test/test_nontabbed_reconfig.c)
add_dependencies(test_nontabbed_reconfig legacy_reconfig_fixture)
target_link_libraries(test_nontabbed_reconfig ws2_32 ${platform_libraries})
# This test refuses to run on the user's visible desktop.
add_executable(hidden_desktop ${CMAKE_SOURCE_DIR}/test/hidden_desktop.c)
target_link_libraries(hidden_desktop user32 shell32)
add_test(NAME win_nontabbed_reconfig
  COMMAND hidden_desktop $<TARGET_FILE:test_nontabbed_reconfig>)
set_tests_properties(win_nontabbed_reconfig PROPERTIES TIMEOUT 30)

add_executable(puttytel
  window.c
  putty.c
  help.c
  ${CMAKE_SOURCE_DIR}/stubs/no-gss.c
  ${CMAKE_SOURCE_DIR}/stubs/no-ca-config.c
  ${CMAKE_SOURCE_DIR}/stubs/no-console.c
  ${CMAKE_SOURCE_DIR}/stubs/no-rand.c
  ${CMAKE_SOURCE_DIR}/stubs/no-dit.c
  ${CMAKE_SOURCE_DIR}/proxy/nocproxy.c
  ${CMAKE_SOURCE_DIR}/proxy/nosshproxy.c
  puttytel.rc)
be_list(puttytel PuTTYtel SERIAL OTHERBACKENDS)
add_dependencies(puttytel generated_licence_h)
target_link_libraries(puttytel
  guiterminal guimisc eventloop otherbackends settings network utils
  ${platform_libraries})
set_target_properties(puttytel PROPERTIES WIN32_EXECUTABLE ON)
installed_program(puttytel)

# Historical production GUI with only a test entry wrapper isolating settings.
get_target_property(legacy_reconfig_sources puttytel SOURCES)
list(FILTER legacy_reconfig_sources EXCLUDE REGEX "window\\.c$|TARGET_OBJECTS")
add_executable(legacy_reconfig_fixture
  ${CMAKE_SOURCE_DIR}/test/legacy_reconfig_fixture.c ${legacy_reconfig_sources})
be_list(legacy_reconfig_fixture PuTTYtel SERIAL OTHERBACKENDS)
add_dependencies(legacy_reconfig_fixture generated_licence_h)
target_link_libraries(legacy_reconfig_fixture
  guiterminal guimisc eventloop otherbackends settings network utils ${platform_libraries})
set_target_properties(legacy_reconfig_fixture PROPERTIES WIN32_EXECUTABLE ON)

# The GNU-style clang driver also embeds a CMake manifest, which
# collides with the manifest already stored in the .rc file.
# Manifest suppression is applied after every Windows GUI target exists.

add_executable(puttygen
  puttygen.c
  ${CMAKE_SOURCE_DIR}/stubs/no-timing.c
  noise.c
  no-jump-list.c
  storage.c
  help.c
  ${CMAKE_SOURCE_DIR}/sshpubk.c
  ${CMAKE_SOURCE_DIR}/sshrand.c
  controls.c
  puttygen.rc)
add_dependencies(puttygen generated_licence_h)
target_link_libraries(puttygen
  keygen guimisc crypto utils
  ${platform_libraries})
set_target_properties(puttygen PROPERTIES WIN32_EXECUTABLE ON)
installed_program(puttygen)

if(HAVE_CONPTY)
  add_executable(pterm
    window.c
    pterm.c
    help.c
    conpty.c
    ${CMAKE_SOURCE_DIR}/stubs/no-gss.c
    ${CMAKE_SOURCE_DIR}/stubs/no-ca-config.c
    ${CMAKE_SOURCE_DIR}/stubs/no-console.c
    ${CMAKE_SOURCE_DIR}/stubs/no-rand.c
    ${CMAKE_SOURCE_DIR}/stubs/no-dit.c
    ${CMAKE_SOURCE_DIR}/proxy/nosshproxy.c
    pterm.rc)
  be_list(pterm pterm)
  add_dependencies(pterm generated_licence_h)
  target_link_libraries(pterm
    guiterminal guimisc eventloop settings network utils
    ${platform_libraries})
  set_target_properties(pterm PROPERTIES WIN32_EXECUTABLE ON)
  installed_program(pterm)
else()
  message("ConPTY not available; cannot build Windows pterm")
endif()

add_executable(test_split_into_argv
  test/test_split_into_argv.c)
target_compile_definitions(test_split_into_argv PRIVATE TEST)
target_link_libraries(test_split_into_argv utils ${platform_libraries})

add_executable(test_screenshot
  test/test_screenshot.c)
target_link_libraries(test_screenshot utils ${platform_libraries})

add_executable(test_lineedit
  ${CMAKE_SOURCE_DIR}/test/test_lineedit.c
  ${CMAKE_SOURCE_DIR}/stubs/no-gss.c
  ${CMAKE_SOURCE_DIR}/stubs/no-logging.c
  ${CMAKE_SOURCE_DIR}/stubs/no-printing.c
  ${CMAKE_SOURCE_DIR}/stubs/no-storage.c
  ${CMAKE_SOURCE_DIR}/stubs/no-timing.c
  no-jump-list.c)
target_link_libraries(test_lineedit
  guiterminal settings eventloop utils ${platform_libraries})

add_executable(test_terminal
  ${CMAKE_SOURCE_DIR}/test/test_terminal.c
  ${CMAKE_SOURCE_DIR}/stubs/no-gss.c
  ${CMAKE_SOURCE_DIR}/stubs/no-storage.c
  ${CMAKE_SOURCE_DIR}/stubs/no-timing.c
  no-jump-list.c)
target_link_libraries(test_terminal
  guiterminal settings eventloop utils ${platform_libraries})

add_sources_from_current_dir(test_conf no-jump-list.c handle-wait.c)

if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND
   NOT CMAKE_C_COMPILER_FRONTEND_VARIANT MATCHES "MSVC")
  # This must follow CMake's /MANIFEST:EMBED in the link line.
  foreach(tgt putty puttytel legacy_reconfig_fixture pageant puttygen pterm plink pscp psftp test_win_app test_backend_end)
    if(TARGET ${tgt})
      target_link_libraries(${tgt} "-Wl,/MANIFEST:NO")
    endif()
  endforeach()
endif()
