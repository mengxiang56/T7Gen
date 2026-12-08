cmake_minimum_required(VERSION 3.16)
project(MGen LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_path(Z3_INCLUDE_DIR z3++.h)
# Use the shipped solver when available. Its directory also contains an older
# libstdc++, so expose only libz3 to the rebuilt process through this directory.
set(shipped_solver "${CMAKE_CURRENT_SOURCE_DIR}/../libs/libz3.so.4.13")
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
add_library(h240-sat-router STATIC tsmc7/sat_router.cpp)
add_library(mgen-routing STATIC
  routing/jobs_grid.cpp
  routing/net_route.cpp
  routing/search.cpp
  routing/native_rows.cpp
  routing/h240_single.cpp)
target_compile_options(mgen-routing PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(mgen-routing PRIVATE h240-sat-router)

add_executable(stdgen-rebuilt main.cpp placement.cpp single_block.cpp placement_blocks.cpp tsmc7/block_contacts.cpp tsmc7/paired_rows.cpp gds.cpp tsmc7/channel.cpp tsmc7/multirow.cpp tsmc7/row_access.cpp)
target_compile_options(stdgen-rebuilt PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(stdgen-rebuilt PRIVATE ${Z3_INCLUDE_DIR})
target_link_libraries(stdgen-rebuilt PRIVATE mgen-routing ${Z3_LIBRARY})

# Keep the historical build and install entry points for existing scripts.
add_custom_command(TARGET stdgen-rebuilt POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E create_symlink "$<TARGET_FILE_NAME:stdgen-rebuilt>" "$<TARGET_FILE_DIR:stdgen-rebuilt>/stdgen-rebuilt"
  COMMAND ${CMAKE_COMMAND} -E create_symlink "$<TARGET_FILE_NAME:stdgen-rebuilt>" "$<TARGET_FILE_DIR:stdgen-rebuilt>/StdGen")
if(DEFINED solver_dir)
  set_target_properties(stdgen-rebuilt PROPERTIES INSTALL_RPATH "$ORIGIN/../lib/stdgen")
  install(FILES "${shipped_solver}" DESTINATION lib/stdgen COMPONENT Solver)
endif()
set_target_properties(stdgen-rebuilt PROPERTIES OUTPUT_NAME MGen)
install(TARGETS stdgen-rebuilt RUNTIME DESTINATION bin COMPONENT Runtime)
install(PROGRAMS "$<TARGET_FILE_DIR:stdgen-rebuilt>/StdGen" DESTINATION bin COMPONENT Runtime)

add_executable(routing-capacity-check EXCLUDE_FROM_ALL verification/routing_capacity.cpp)
target_compile_options(routing-capacity-check PRIVATE -Wall -Wextra -Wpedantic)
add_executable(routing-ties-check EXCLUDE_FROM_ALL verification/routing_ties.cpp)
target_compile_options(routing-ties-check PRIVATE -Wall -Wextra -Wpedantic)

add_executable(gate-coloring-check EXCLUDE_FROM_ALL verification/gate_coloring.cpp)
target_compile_options(gate-coloring-check PRIVATE -Wall -Wextra -Wpedantic)

add_executable(h240-metal-access-check EXCLUDE_FROM_ALL verification/h240_metal_access.cpp)
target_compile_options(h240-metal-access-check PRIVATE -Wall -Wextra -Wpedantic)

add_executable(h240-native-tracks-check EXCLUDE_FROM_ALL verification/native_tracks.cpp tsmc7/row_access.cpp)
target_include_directories(h240-native-tracks-check PRIVATE ${Z3_INCLUDE_DIR})
target_link_libraries(h240-native-tracks-check PRIVATE ${Z3_LIBRARY})
target_compile_options(h240-native-tracks-check PRIVATE -Wall -Wextra -Wpedantic)

foreach(target routing-capacity-check routing-ties-check h240-native-tracks-check)
  target_link_libraries(${target} PRIVATE mgen-routing)
endforeach()
file(GLOB sat_worker_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tsmc7/h240_sat/*.py")
foreach(worker IN LISTS sat_worker_files)
  get_filename_component(filename "${worker}" NAME)
  configure_file("${worker}" "${CMAKE_CURRENT_BINARY_DIR}/h240_sat/${filename}" COPYONLY)
endforeach()
install(DIRECTORY tsmc7/h240_sat DESTINATION bin COMPONENT Runtime FILES_MATCHING PATTERN "*.py")

foreach(module prepare_routed_fixture prepare_trial library_abutment separate_power)
  configure_file("tsmc7/${module}.py" "h240_lef/${module}.py" COPYONLY)
  install(FILES "tsmc7/${module}.py" DESTINATION bin/h240_lef COMPONENT Runtime)
endforeach()

add_executable(h240-block-contacts-check EXCLUDE_FROM_ALL verification/block_contacts.cpp tsmc7/block_contacts.cpp)
target_include_directories(h240-block-contacts-check PRIVATE ${Z3_INCLUDE_DIR})
target_link_libraries(h240-block-contacts-check PRIVATE mgen-routing ${Z3_LIBRARY})
