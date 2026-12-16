cmake_minimum_required(VERSION 3.16)
project(MGen LANGUAGES CXX)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_path(Z3_INCLUDE_DIR z3++.h)
# Use the shipped solver when available. Its directory also contains an older
# libstdc++, so expose only libz3 to the rebuilt process through this directory.
set(shipped_solver "${CMAKE_CURRENT_SOURCE_DIR}/libs/libz3.so.4.13")
if(EXISTS "${shipped_solver}" AND NOT DEFINED Z3_LIBRARY)
  set(solver_dir "${CMAKE_CURRENT_BINARY_DIR}/solver")
  file(MAKE_DIRECTORY "${solver_dir}")
  file(CREATE_LINK "${shipped_solver}" "${solver_dir}/libz3.so.4.13" SYMBOLIC)
  set(Z3_LIBRARY "${solver_dir}/libz3.so.4.13")
else()
  find_library(Z3_LIBRARY NAMES z3)
endif()
if(NOT Z3_INCLUDE_DIR OR NOT Z3_LIBRARY)
  message(FATAL_ERROR "Install Z3 C++ development files")
endif()

set(tsmc7 src/tech/tsmc7)
add_library(h240-sat-router STATIC ${tsmc7}/sat_router.cpp)
add_library(mgen-routing STATIC
  src/routing/jobs_grid.cpp
  src/routing/net_route.cpp
  src/routing/search.cpp
  src/routing/negotiation.cpp
  src/routing/window_repair.cpp
  src/routing/native_rows.cpp
  ${tsmc7}/channel_solver.cpp
  ${tsmc7}/diffusion_seams.cpp
  ${tsmc7}/single_row_geometry.cpp
  ${tsmc7}/row_access.cpp
  src/routing/single_row_search.cpp
  src/routing/single_row_trunks.cpp
  src/routing/single_row_contacts.cpp
  src/routing/h240_single.cpp)
target_link_libraries(mgen-routing PRIVATE h240-sat-router ${Z3_LIBRARY})
target_include_directories(mgen-routing PRIVATE ${Z3_INCLUDE_DIR})

add_library(mgen-local-placement STATIC
  src/placement/placement.cpp
  src/placement/row_assignment.cpp
  src/placement/route_feedback.cpp
  src/placement/row_trails.cpp
  src/placement/paired_trails.cpp
  src/placement/paired_segments.cpp
  src/placement/stack_trails.cpp
  src/placement/partition_tiles.cpp
  src/placement/cone_tiles.cpp
  src/placement/fusion_tiles.cpp
  src/placement/tile_frontier.cpp
  src/placement/area_seeds.cpp
  src/placement/tile_refinement.cpp
  src/placement/routed_refinement.cpp
  src/placement/row_compaction.cpp
  src/placement/row_exchange.cpp
  src/placement/row_rethread.cpp
  src/placement/trail_cones.cpp
  src/placement/single_row_orders.cpp
  src/placement/producer_schedule.cpp
  src/placement/placement_blocks.cpp
  ${tsmc7}/paired_rows.cpp
  src/placement/sa_global.cpp
  src/placement/euler_block.cpp
  src/placement/h240_blocks.cpp
  src/placement/single_block.cpp
  ${tsmc7}/block_contacts.cpp)
target_link_libraries(mgen-local-placement PUBLIC mgen-routing ${Z3_LIBRARY})

add_executable(stdgen-rebuilt
  src/io/main.cpp
  src/io/candidate_snapshot.cpp
  src/io/gds.cpp
  ${tsmc7}/channel.cpp
  ${tsmc7}/multirow.cpp)
target_link_libraries(stdgen-rebuilt PRIVATE mgen-local-placement OpenSSL::Crypto)

add_executable(gate-coloring-check EXCLUDE_FROM_ALL tests/unit/gate_coloring.cpp)
add_executable(h240-metal-access-check EXCLUDE_FROM_ALL tests/unit/h240_metal_access.cpp)
add_executable(h240-native-tracks-check EXCLUDE_FROM_ALL tests/unit/native_tracks.cpp)
add_executable(h240-block-contacts-check EXCLUDE_FROM_ALL tests/unit/block_contacts.cpp ${tsmc7}/block_contacts.cpp)

add_executable(h240-placement-check EXCLUDE_FROM_ALL tests/unit/h240_placement.cpp src/io/gds.cpp)
target_link_libraries(h240-placement-check PRIVATE mgen-local-placement)

foreach(target h240-sat-router mgen-routing stdgen-rebuilt mgen-local-placement h240-placement-check
               gate-coloring-check
               h240-metal-access-check h240-native-tracks-check h240-block-contacts-check)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endforeach()
foreach(target stdgen-rebuilt mgen-local-placement h240-placement-check h240-native-tracks-check h240-block-contacts-check)
  target_include_directories(${target} PRIVATE ${Z3_INCLUDE_DIR})
endforeach()
foreach(target h240-native-tracks-check h240-block-contacts-check)
  target_link_libraries(${target} PRIVATE mgen-routing)
endforeach()
target_link_libraries(h240-metal-access-check PRIVATE mgen-routing)
target_link_libraries(h240-native-tracks-check PRIVATE ${Z3_LIBRARY})
target_link_libraries(h240-block-contacts-check PRIVATE ${Z3_LIBRARY})

set_target_properties(stdgen-rebuilt PROPERTIES OUTPUT_NAME MGen)
# Keep the historical names available in both the build and install directories.
add_custom_command(TARGET stdgen-rebuilt POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E create_symlink "$<TARGET_FILE_NAME:stdgen-rebuilt>" "$<TARGET_FILE_DIR:stdgen-rebuilt>/stdgen-rebuilt"
  COMMAND ${CMAKE_COMMAND} -E create_symlink "$<TARGET_FILE_NAME:stdgen-rebuilt>" "$<TARGET_FILE_DIR:stdgen-rebuilt>/StdGen")
if(DEFINED solver_dir)
  set_target_properties(stdgen-rebuilt PROPERTIES INSTALL_RPATH "$ORIGIN/../lib/stdgen")
  # Only expose the solver, never add the directory containing the old
  # libstdc++ to RUNPATH. A full install shares Z3 across experiment prefixes.
  get_filename_component(shared_solver "${shipped_solver}" REALPATH)
  string(CONFIGURE [=[
    set(dir "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/stdgen")
    set(link "${dir}/libz3.so.4.13")
    set(target "@shared_solver@")
    if(NOT EXISTS "${target}")
      message(FATAL_ERROR "Missing shared Z3: ${target}")
    endif()
    get_filename_component(prefix "${CMAKE_INSTALL_PREFIX}" REALPATH)
    if(prefix STREQUAL "@CMAKE_CURRENT_SOURCE_DIR@")
      set(target "../../libs/libz3.so.4.13")
    endif()
    if(EXISTS "${link}" AND NOT IS_SYMLINK "${link}")
      # Upgrade an old full install only if it is an exact duplicate.
      file(SHA256 "@shared_solver@" original_hash)
      file(SHA256 "${link}" installed_hash)
      if(NOT original_hash STREQUAL installed_hash)
        message(FATAL_ERROR "Refusing to replace a different Z3 at ${link}")
      endif()
    endif()
    if(IS_SYMLINK "${link}")
      file(READ_SYMLINK "${link}" previous_target)
    endif()
    if(NOT target STREQUAL previous_target)
      file(MAKE_DIRECTORY "${dir}")
      file(CREATE_LINK "${target}" "${link}" SYMBOLIC)
    endif()
  ]=] install_solver @ONLY)
  install(CODE "${install_solver}" COMPONENT Solver)

  # A self-contained solver is opt-in. Never install a file through a link
  # from a previous shared installation.
  install(CODE [[
    if(CMAKE_INSTALL_COMPONENT STREQUAL "BundledSolver" AND
       IS_SYMLINK "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/stdgen/libz3.so.4.13")
      message(FATAL_ERROR "Install BundledSolver into a fresh Runtime prefix")
    endif()
  ]] COMPONENT BundledSolver)
  install(FILES "${shared_solver}" DESTINATION lib/stdgen RENAME libz3.so.4.13
          COMPONENT BundledSolver EXCLUDE_FROM_ALL)
endif()
install(TARGETS stdgen-rebuilt RUNTIME DESTINATION bin COMPONENT Runtime)
install(PROGRAMS
  "$<TARGET_FILE_DIR:stdgen-rebuilt>/StdGen"
  "$<TARGET_FILE_DIR:stdgen-rebuilt>/stdgen-rebuilt"
  DESTINATION bin COMPONENT Runtime)

foreach(bundle h240_sat h240_lef)
  file(GLOB modules CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/${bundle}/*.py")
  foreach(module IN LISTS modules)
    get_filename_component(filename "${module}" NAME)
    configure_file("${module}" "${bundle}/${filename}" COPYONLY)
  endforeach()
  install(FILES ${modules} DESTINATION "bin/${bundle}" COMPONENT Runtime)
endforeach()
