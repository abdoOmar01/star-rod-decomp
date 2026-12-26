cmake_minimum_required(VERSION 3.20)
project(star-rod C)

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

file(GLOB ROMS "${CMAKE_SOURCE_DIR}/*.nes")
list(GET ROMS 0 FIRST_ROM)
set(ROM "${FIRST_ROM}" CACHE FILEPATH "Path to the Kirby's Adventure (USA) (Rev A) iNES ROM")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)

set(GEN "${CMAKE_SOURCE_DIR}/gen")
set(GEN_SOURCES ${GEN}/dispatch.c)
# the banks before 18 hold only rooms and other data
set(CODE_BANKS)
foreach(b RANGE 18 62)
  list(APPEND CODE_BANKS ${b})
endforeach()
foreach(b ${CODE_BANKS})
  list(APPEND GEN_SOURCES ${GEN}/bank${b}.c)
endforeach()

file(GLOB TOOL_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tools/*.py)
file(GLOB OVERRIDE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.c)
file(GLOB COVERAGE_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/coverage*.txt)

add_custom_command(
  OUTPUT ${GEN_SOURCES} ${GEN}/funcs.h ${GEN}/symbols.h ${GEN}/vars.h
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/recomp.py --rom ${ROM} --out ${GEN} --src ${CMAKE_SOURCE_DIR}/src
  DEPENDS ${TOOL_SOURCES} ${OVERRIDE_SOURCES} ${COVERAGE_FILES} ${CMAKE_SOURCE_DIR}/config/star-rod.yaml ${ROM}
  COMMENT "Recompiling 6502 code from the ROM"
  VERBATIM)

set(ROM_DATA "${CMAKE_BINARY_DIR}/rom_data.c")
add_custom_command(
  OUTPUT ${ROM_DATA}
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/rom.py ${ROM_DATA} ${ROM}
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/rom.py ${ROM}
  COMMENT "Packing the game's data"
  VERBATIM)

# scenery beside narrow rooms
add_custom_command(
  OUTPUT ${GEN}/scenery.c
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/scenery.py ${GEN}/scenery.c
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/scenery.py ${CMAKE_SOURCE_DIR}/tools/rooms.py ${CMAKE_SOURCE_DIR}/config/scenery.yaml ${ROM}
  VERBATIM)

add_executable(star-rod
  runtime/main.c runtime/cpu.c runtime/ppu.c runtime/apu.c runtime/state.c runtime/mmc3.c runtime/wide.c runtime/grow.c runtime/settings.c runtime/decomp.c
  ${OVERRIDE_SOURCES}
  ${GEN_SOURCES} ${ROM_DATA} ${GEN}/scenery.c)

target_include_directories(star-rod PRIVATE runtime ${GEN} ${SDL2_INCLUDE_DIRS})
target_compile_options(star-rod PRIVATE "$<$<COMPILE_LANGUAGE:C>:-Wall;-Wno-unused-label;-Wno-unused-parameter>")
# generated code has very large functions; -O1 keeps compile time sane
set_source_files_properties(${GEN_SOURCES} ${ROM_DATA} PROPERTIES COMPILE_OPTIONS "-O1")

option(STATIC_SDL "Link SDL2 statically" ON)
if(STATIC_SDL)
  string(REPLACE "-mwindows" "" SDL_LIBS "${SDL2_STATIC_LDFLAGS}")
  string(REPLACE "-lSDL2main" "" SDL_LIBS "${SDL_LIBS}")
  separate_arguments(SDL_LIBS)
  target_link_libraries(star-rod PRIVATE -static ${SDL_LIBS})
else()
  target_link_libraries(star-rod PRIVATE ${SDL2_LINK_LIBRARIES})
endif()

option(WIN32_GUI "Build as a Windows GUI app (no console window)" ON)
if(WIN32_GUI)
  target_link_options(star-rod PRIVATE -mwindows)
endif()

option(TEST_COVERAGE "Count executed lines of src/, for tools/tested.py" OFF)
if(TEST_COVERAGE)
  set_source_files_properties(${OVERRIDE_SOURCES} PROPERTIES COMPILE_OPTIONS "--coverage;-O0")
  set_source_files_properties(runtime/main.c PROPERTIES COMPILE_DEFINITIONS COUNTERS="${CMAKE_BINARY_DIR}/runs")
  target_link_options(star-rod PRIVATE --coverage)
endif()
