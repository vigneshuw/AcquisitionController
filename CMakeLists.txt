cmake_minimum_required(VERSION 3.20)
project(AcquisitionController LANGUAGES CXX)

# Use standard C++20 for the controller, hardware adapters, and bench.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# libxml2 validates the Navigator profile. The Modbus server uses libmodbus.
find_package(Threads REQUIRED)
find_package(LibXml2 REQUIRED)
find_path(MODBUS_INCLUDE_DIR modbus.h PATH_SUFFIXES modbus REQUIRED)
find_library(MODBUS_LIBRARY modbus REQUIRED)
add_library(libmodbus UNKNOWN IMPORTED)
set_target_properties(libmodbus PROPERTIES IMPORTED_LOCATION "${MODBUS_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${MODBUS_INCLUDE_DIR}")
find_package(nlohmann_json CONFIG REQUIRED)

# This project configures the hardware and synthetic targets together, so the
# hardware SDKs must be available even when building only AcquisitionPlcBench.
find_package(cppzmq CONFIG REQUIRED)
find_package(bgapi 2.17 CONFIG REQUIRED COMPONENTS genicam PATHS /opt/baumer/lib/cmake/bgapi)
find_path(DAQNAVI_INCLUDE bdaqctrl.h HINTS /opt/advantech/inc REQUIRED)
find_library(DAQNAVI_LIBRARY biodaq HINTS /opt/advantech/libs REQUIRED)

# Import the sibling project's prebuilt archive and its matching headers.
# The cache entry lets a caller use a library from another build directory.
function(import_device target project_dir)
    set(root "${CMAKE_CURRENT_SOURCE_DIR}/../${project_dir}")
    set(${target}_ARCHIVE "${root}/cmake-build-debug/lib${target}.a" CACHE FILEPATH "Compiled ${target} archive")
    if(NOT EXISTS "${${target}_ARCHIVE}")
        message(FATAL_ERROR "Build target ${target} in ${project_dir} or set ${target}_ARCHIVE")
    endif()
    add_library(${target} STATIC IMPORTED)
    set_target_properties(${target} PROPERTIES IMPORTED_LOCATION "${${target}_ARCHIVE}"
        INTERFACE_INCLUDE_DIRECTORIES "${root}/src")
endfunction()
import_device(c350 C350CameraControl)
import_device(vi_daq IDAQ974-VIControl)
target_link_libraries(c350 INTERFACE bgapi::bgapi2_genicam Threads::Threads)
target_include_directories(vi_daq SYSTEM INTERFACE "${DAQNAVI_INCLUDE}")
target_link_libraries(vi_daq INTERFACE "${DAQNAVI_LIBRARY}" cppzmq Threads::Threads)

# Share the state machine and Modbus server between the executables and tests.
add_library(cycle_controller STATIC src/Controller.cpp)
target_link_libraries(cycle_controller PUBLIC Threads::Threads nlohmann_json::nlohmann_json)
target_include_directories(cycle_controller PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_library(plc_server STATIC src/PlcServer.cpp)
target_link_libraries(plc_server PUBLIC cycle_controller libmodbus)

# Both executables use the same entry point and supply their own device adapters.
add_executable(AcquisitionController src/main.cpp src/Devices.cpp)
target_link_libraries(AcquisitionController PRIVATE plc_server c350 vi_daq LibXml2::LibXml2)
# The bench executable shares the production command path and links only synthetic devices.
add_executable(AcquisitionPlcBench src/main.cpp tests/PlcBenchDevices.cpp)
target_link_libraries(AcquisitionPlcBench PRIVATE plc_server)

# Profiles with a manual_ops_ui section need this option enabled at build time.
option(ACQUISITION_MANUAL_OPS_UI "Build the local operator web UI server" OFF)
if(ACQUISITION_MANUAL_OPS_UI)
    find_package(PkgConfig REQUIRED)
    # Ubuntu's split cpp-httplib header calls OpenSSL from the HTTP worker pool.
    pkg_check_modules(HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib openssl)
    add_library(manual_ops_server STATIC src/ManualOpsServer.cpp src/MeltDetails.cpp)
    target_link_libraries(manual_ops_server PUBLIC cycle_controller PRIVATE PkgConfig::HTTPLIB)
    target_compile_definitions(manual_ops_server INTERFACE ACQUISITION_MANUAL_OPS_UI)
    target_link_libraries(AcquisitionController PRIVATE manual_ops_server)
    target_link_libraries(AcquisitionPlcBench PRIVATE manual_ops_server)
endif()

# The automated tests use synthetic devices and local protocol connections.
include(CTest)
if(BUILD_TESTING)
    add_executable(cycle_test tests/cycle_test.cpp)
    target_link_libraries(cycle_test PRIVATE cycle_controller)
    add_test(NAME cycle_lifecycle COMMAND cycle_test)
    add_executable(plc_test tests/plc_test.cpp)
    target_include_directories(plc_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../IDAQ974-VIControl/src")
    target_link_libraries(plc_test PRIVATE plc_server)
    add_test(NAME plc_loopback COMMAND plc_test
        "${CMAKE_CURRENT_SOURCE_DIR}/../IDAQ974-VIControl/tests/vi_monitor_config.json")
    if(ACQUISITION_MANUAL_OPS_UI)
        # The Python end-to-end test drives the synthetic PLC bench over HTTP and Modbus.
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME operator_handshake COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/operator_handshake.py" $<TARGET_FILE:AcquisitionPlcBench>)
            set_tests_properties(operator_handshake PROPERTIES TIMEOUT 25)
        endif()
    endif()
    set_tests_properties(cycle_lifecycle plc_loopback PROPERTIES TIMEOUT 20)
endif()
