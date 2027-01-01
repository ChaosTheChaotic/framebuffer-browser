cmake_minimum_required(VERSION 3.29)
project(fbbrowser LANGUAGES CXX)

include(FetchContent)

set(FBB_CURSIX_TAG "main" CACHE STRING
    "cursix branch/tag/commit to fetch (non-Nix builds)")

# Honour the dev shell environment, but -D on the command line still wins
if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_CURSIX
   AND DEFINED ENV{FETCHCONTENT_SOURCE_DIR_CURSIX})
  set(FETCHCONTENT_SOURCE_DIR_CURSIX "$ENV{FETCHCONTENT_SOURCE_DIR_CURSIX}")
endif()

FetchContent_Declare(cursix
  GIT_REPOSITORY https://github.com/ChaosTheChaotic/cursix.git
  GIT_TAG        "${FBB_CURSIX_TAG}"
  GIT_SHALLOW    TRUE
  EXCLUDE_FROM_ALL
  SYSTEM
)
# Embed only the preload library: no cursix tests, no static lib, no install
# rules of its own. Normal variables: nested option() honours them (CMP0077).
set(BUILD_TESTING OFF)
set(BUILD_STATIC OFF)
FetchContent_MakeAvailable(cursix)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)

add_compile_options(
	$<$<CONFIG:Release>:$<$<CXX_COMPILER_ID:MSVC>:/O2>>
	$<$<CONFIG:Release>:$<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-O3>>
)

set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui GuiPrivate Network WebEngineWidgets Concurrent DBus)
add_definitions (-DQT_DISABLE_DEPRECATED_BEFORE=0x060000)

find_library(FBB_ADBLOCK fbb_adblock REQUIRED)
find_package(qtermwidget6 REQUIRED)

set(PROJECT_SOURCES
	main.cc
	mainwindow.cc
	mainwindow.hh
	adblock.cc
	adblock.hh
	adblock.qrc
	omnibox.cc
	omnibox.hh
	filechooser.cc
	filechooser.hh
	idleinhibitor.cc
	idleinhibitor.hh
	vtguard.cc
	vtguard.hh
)

add_executable(fbbrowser
	${PROJECT_SOURCES}
)

# The $<TARGET_FILE:cursix> reference creates a target-level dependency,
# so the shim is built even though EXCLUDE_FROM_ALL removed it from `all`.
add_custom_command(TARGET fbbrowser POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:cursix>
          $<TARGET_FILE_DIR:fbbrowser>/libcursix.so)

install(TARGETS fbbrowser RUNTIME DESTINATION libexec/fbbrowser)
install(FILES $<TARGET_FILE:cursix> DESTINATION lib/fbbrowser)

target_link_libraries(fbbrowser PRIVATE
	Qt6::Core
	Qt6::Gui
	Qt6::GuiPrivate
	Qt6::WebEngineWidgets
	Qt6::Network
	Qt6::Concurrent
	Qt6::DBus
	${FBB_ADBLOCK}
	qtermwidget6
	gcc_s
	util
	rt
	pthread
	m
	dl
	c
)
