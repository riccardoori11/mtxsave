cmake_minimum_required(VERSION 3.20)
project(mtxsave VERSION 0.18.1 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "mtxsave currently supports Linux.")
endif()
add_executable(mtxsave src/main.cpp src/agents.cpp src/codex.cpp src/history.cpp src/picker.cpp src/process.cpp src/project.cpp)
target_include_directories(mtxsave PRIVATE include)
target_compile_features(mtxsave PRIVATE cxx_std_20)
target_compile_options(mtxsave PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
include(CTest)
if(BUILD_TESTING)
  foreach(name suspended recover update codex agents menu)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -E env MTXSAVE_BINARY=$<TARGET_FILE:mtxsave>
             python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_${name}.py)
  endforeach()
endif()
include(GNUInstallDirs)
install(TARGETS mtxsave RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES completions/bash/mtxsave
  DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions)
install(FILES completions/zsh/_mtxsave
  DESTINATION ${CMAKE_INSTALL_DATADIR}/zsh/site-functions)
install(FILES completions/fish/mtxsave.fish
  DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)
# Bundled tmux-resurrect; scripts keep their executable bit.
set(MTXSAVE_EXEC_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
install(DIRECTORY third_party/tmux-resurrect/
  DESTINATION ${CMAKE_INSTALL_DATADIR}/mtxsave/tmux-resurrect
  FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ
  PATTERN "*.sh" PERMISSIONS ${MTXSAVE_EXEC_PERMISSIONS}
  PATTERN "*.exp" PERMISSIONS ${MTXSAVE_EXEC_PERMISSIONS}
  PATTERN "resurrect.tmux" PERMISSIONS ${MTXSAVE_EXEC_PERMISSIONS})
