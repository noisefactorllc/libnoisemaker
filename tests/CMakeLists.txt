if(NM_BUILD_GPU)
  add_executable(test_device gpu/test_device.cpp)
  target_include_directories(test_device PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_device PRIVATE noisemaker_gpu)
  add_test(NAME test_device COMMAND test_device)

  add_executable(test_backend_pixels gpu/test_backend_pixels.cpp)
  target_include_directories(test_backend_pixels PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_backend_pixels PRIVATE noisemaker_dawn)
  add_test(NAME test_backend_pixels COMMAND test_backend_pixels)
  set_tests_properties(test_backend_pixels PROPERTIES TIMEOUT 60)

  # Inject a real device loss into the renderer's test build after a draw.
  file(READ "${PROJECT_SOURCE_DIR}/tools/nm-render/main.cpp" _nm_renderer)
  set(_nm_draw "pipeline.render(fixture.time);")
  string(REPLACE "${_nm_draw}" "" _nm_without_draw "${_nm_renderer}")
  string(LENGTH "${_nm_renderer}" _nm_source_length)
  string(LENGTH "${_nm_without_draw}" _nm_without_length)
  string(LENGTH "${_nm_draw}" _nm_draw_length)
  math(EXPR _nm_removed "${_nm_source_length} - ${_nm_without_length}")
  if(NOT _nm_removed EQUAL _nm_draw_length)
    message(FATAL_ERROR "nm-render device-loss injection point changed")
  endif()
  string(REPLACE "${_nm_draw}" "${_nm_draw}\n                    nm_test_after_draw(device);" _nm_renderer "${_nm_renderer}")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/nm_render_loss.inc" "${_nm_renderer}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/tools/nm-render/main.cpp")
  add_executable(test_nm_render_loss gpu/test_nm_render_loss.cpp ${PROJECT_SOURCE_DIR}/tools/nm-render/png.cpp)
  target_include_directories(test_nm_render_loss PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}
    ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/tools/nm-render)
  target_link_libraries(test_nm_render_loss PRIVATE noisemaker_dawn)
  foreach(mode single batch)
    add_test(NAME nm_render_loss_${mode} COMMAND test_nm_render_loss "${mode}"
      "${PROJECT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/nm_render_loss_${mode}")
    set_tests_properties(nm_render_loss_${mode} PROPERTIES TIMEOUT 60)
  endforeach()

  # nm-render's PNG codec, built with nm-render.
  add_executable(test_png gpu/test_png.cpp ${PROJECT_SOURCE_DIR}/tools/nm-render/png.cpp)
  target_include_directories(test_png PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tools/nm-render)
  add_test(NAME test_png COMMAND test_png)

  # nm-render writes the frame as the reference page presents it.
  add_executable(png_layout gpu/png_layout.cpp ${PROJECT_SOURCE_DIR}/tools/nm-render/png.cpp)
  target_include_directories(png_layout PRIVATE ${PROJECT_SOURCE_DIR}/tools/nm-render)
  add_test(NAME nm_render_orientation COMMAND "${CMAKE_COMMAND}" "-DNM_RENDER=$<TARGET_FILE:nm-render>"
    "-DPNG_LAYOUT=$<TARGET_FILE:png_layout>" "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/nm_render_orientation"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/gpu/nm_render_orientation.cmake")

  # A minted graph renders as its DSL does.
  add_test(NAME nm_render_graph COMMAND "${CMAKE_COMMAND}" "-DNM_RENDER=$<TARGET_FILE:nm-render>"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}" "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/nm_render_graph"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/gpu/nm_render_graph.cmake")

  # nm-render with valid and malformed Portable sidecars.
  add_test(NAME nm_render_portable COMMAND "${CMAKE_COMMAND}" "-DNM_RENDER=$<TARGET_FILE:nm-render>"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}" "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/nm_render_portable"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/gpu/nm_render_portable.cmake")

  add_test(NAME nm_render_async_seed COMMAND "${CMAKE_COMMAND}" "-DNM_RENDER=$<TARGET_FILE:nm-render>"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}" "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/nm_render_async_seed"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/gpu/nm_render_async_seed.cmake")

  add_executable(test_context capi/test_context.c)
  target_link_libraries(test_context PRIVATE noisemaker)
  add_test(NAME test_context COMMAND test_context)
endif()

add_executable(test_compile capi/test_compile.c)
target_link_libraries(test_compile PRIVATE noisemaker_core)
add_test(NAME test_compile COMMAND test_compile)

add_executable(test_unparse capi/test_unparse.c)
target_link_libraries(test_unparse PRIVATE noisemaker_core)
add_test(NAME test_unparse COMMAND test_unparse)

# The C++ API test sees only the installed headers and the exported symbols.
add_executable(test_facade cxx/test_facade.cpp)
target_link_libraries(test_facade PRIVATE noisemaker_core)
add_test(NAME test_facade COMMAND test_facade)
set_tests_properties(test_facade PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

add_library(noisemaker_core_internal INTERFACE)
target_include_directories(noisemaker_core_internal INTERFACE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(noisemaker_core_internal INTERFACE noisemaker_core_impl)

foreach(name test_value test_json test_js_number test_js_syntax test_catalog test_error_formatter test_lexer test_parser test_registry test_validator test_effect_validator test_expander test_resources test_program_state test_unparser)
  add_executable(${name} core/${name}.cpp)
  target_link_libraries(${name} PRIVATE noisemaker_core_internal)
  target_include_directories(${name} PRIVATE ${PROJECT_BINARY_DIR}/generated)
  add_test(NAME ${name} COMMAND ${name})
endforeach()
set_tests_properties(test_effect_validator PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

# Each license notice in the embedded catalog has an entry in the notices file
# that the install ships beside LICENSE.
add_test(NAME catalog_notices COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/catalog/check_notices.py"
  "${PROJECT_BINARY_DIR}/catalog" "${PROJECT_SOURCE_DIR}/src/core/catalog/catalog-NOTICES.txt")

# The tracking statement in the README names the Noisemaker release that
# parity/reference.json locks, and no stale release number.
add_test(NAME readme_lock COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/check-readme-lock.py"
  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

add_executable(test_jsre wgsl/test_jsre.cpp)
target_include_directories(test_jsre PRIVATE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_jsre PRIVATE noisemaker_backend)
add_test(NAME test_jsre COMMAND test_jsre)

# A rejected program's modules are released, no GPU needed.
add_executable(test_backend_compile gpu/test_backend_compile.cpp)
target_include_directories(test_backend_compile PRIVATE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_backend_compile PRIVATE noisemaker_backend)
add_test(NAME test_backend_compile COMMAND test_backend_compile)

# Dispatch targets, texture copies and readbacks over the recording device.
add_executable(test_backend_targets gpu/test_backend_targets.cpp)
target_include_directories(test_backend_targets PRIVATE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_backend_targets PRIVATE noisemaker_backend)
add_test(NAME test_backend_targets COMMAND test_backend_targets)

foreach(name test_async_overlays test_midi_state test_obj_parser test_text_canvas)
  add_executable(${name} host/${name}.cpp)
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${name} PRIVATE noisemaker_host)
  add_test(NAME ${name} COMMAND ${name})
endforeach()

# The shared Windows library exports only the API its installed headers
# declare with NM_API and NM_CXX_API (MSVC exports only what is dllexport).
if(NM_BUILD_SHARED AND MSVC)
  add_test(NAME windows_exports COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/abi/windows_exports.py"
    "$<TARGET_FILE:noisemaker_core>" "${PROJECT_SOURCE_DIR}/include/noisemaker")
endif()

# The shared ELF library exports only the API its installed headers declare
# with NM_API and NM_CXX_API, plus the weak metadata the compiler emits for
# the std:: entities those headers instantiate.
if(NM_BUILD_SHARED AND NOT MSVC AND NOT APPLE)
  add_test(NAME elf_exports COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/abi/elf_exports.py"
    "$<TARGET_FILE:noisemaker_core>" "${PROJECT_SOURCE_DIR}/include/noisemaker")
endif()

# Install this build and use it from a separate project, as qt and the kit will.
string(REPLACE ";" "," _nm_consumer_archs "${CMAKE_OSX_ARCHITECTURES}")
add_test(NAME consumer COMMAND "${CMAKE_COMMAND}"
  "-DBUILD_DIR=${PROJECT_BINARY_DIR}" "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/consumer"
  "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/consumer" "-DCONFIG=$<CONFIG>" "-DGENERATOR=${CMAKE_GENERATOR}"
  "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}" "-DC_COMPILER=${CMAKE_C_COMPILER}"
  "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}" "-DOSX_ARCHITECTURES=${_nm_consumer_archs}"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/consumer/run.cmake")
