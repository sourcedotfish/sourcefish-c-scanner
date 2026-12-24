cmake_minimum_required(VERSION 3.20)
project(sourcefish-c-scanner LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Clang REQUIRED CONFIG)
if(NOT LLVM_VERSION_MAJOR EQUAL 18)
  message(FATAL_ERROR "Clang 18 is needed, found ${LLVM_PACKAGE_VERSION}")
endif()
message(STATUS "LLVM ${LLVM_PACKAGE_VERSION} in ${LLVM_DIR}, Clang in ${Clang_DIR}")

# where the compiler's own headers are, unless --resource-dir says
set(CLANG_RESOURCE_DIR "${LLVM_LIBRARY_DIR}/clang/${LLVM_VERSION_MAJOR}" CACHE PATH "Clang resource directory")

add_executable(sourcefish-c-scanner
  src/main.cpp
  src/files.cpp
  src/output.cpp
  src/plan.cpp
  src/scan.cpp
)
target_compile_features(sourcefish-c-scanner PRIVATE cxx_std_17)
target_compile_options(sourcefish-c-scanner PRIVATE -fno-rtti -Wall -Wno-unused-parameter)
target_compile_definitions(sourcefish-c-scanner PRIVATE CLANG_RESOURCE_DIR="${CLANG_RESOURCE_DIR}")
target_include_directories(sourcefish-c-scanner SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
separate_arguments(LLVM_DEFS NATIVE_COMMAND "${LLVM_DEFINITIONS}")
target_compile_definitions(sourcefish-c-scanner PRIVATE ${LLVM_DEFS})

option(STATIC_CLANG "Link Clang and LLVM in: no libraries to install next to the scanner, and faster" ON)
if(STATIC_CLANG)
  llvm_map_components_to_libnames(LLVM_LIBS support option frontendopenmp frontendhlsl targetparser windowsdriver)
  # Distributions build Clang's libraries for use with libLLVM.so. Linked as
  # well as the static libraries, it would be a second copy of LLVM.
  foreach(lib ${CLANG_EXPORTED_TARGETS})
    get_target_property(needs ${lib} INTERFACE_LINK_LIBRARIES)
    if("LLVM" IN_LIST needs)
      list(REMOVE_ITEM needs LLVM)
      set_target_properties(${lib} PROPERTIES INTERFACE_LINK_LIBRARIES "${needs}")
    endif()
  endforeach()
  target_link_libraries(sourcefish-c-scanner PRIVATE
    clangIndex clangFrontend clangTooling clangDriver clangSerialization clangParse clangSema
    clangAnalysis clangAST clangLex clangBasic ${LLVM_LIBS})
else()
  target_link_libraries(sourcefish-c-scanner PRIVATE clang-cpp LLVM)
endif()

install(TARGETS sourcefish-c-scanner)
