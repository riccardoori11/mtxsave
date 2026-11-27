cmake_minimum_required(VERSION 3.20)
project(mtxsave VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "mtxsave currently supports Linux.")
endif()
add_executable(mtxsave src/main.cpp src/process.cpp src/project.cpp)
target_include_directories(mtxsave PRIVATE include)
target_compile_features(mtxsave PRIVATE cxx_std_20)
target_compile_options(mtxsave PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
include(GNUInstallDirs)
install(TARGETS mtxsave RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES completions/bash/mtxsave
  DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions)
install(FILES completions/zsh/_mtxsave
  DESTINATION ${CMAKE_INSTALL_DATADIR}/zsh/site-functions)
install(FILES completions/fish/mtxsave.fish
  DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)
