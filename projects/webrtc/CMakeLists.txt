cmake_minimum_required(VERSION 3.16)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/board.cmake")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../common")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/main/generate_profiles.py"
    "${WORKSPACE_ROOT}" "${CMAKE_BINARY_DIR}/camera_profiles.h" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/main/generate_motion.py"
    "${WORKSPACE_ROOT}" "${CMAKE_BINARY_DIR}/motion_config.h" COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/config/motion.yaml"
    "${CMAKE_CURRENT_LIST_DIR}/config/webrtc.yaml"
    "${CMAKE_CURRENT_LIST_DIR}/main/generate_motion.py"
    "${WORKSPACE_ROOT}/config/frame_grabber/ov.yaml"
    "${WORKSPACE_ROOT}/config/frame_grabber/gc.yaml"
    "${WORKSPACE_ROOT}/config/frame_grabber/sensors/ov2640.yaml"
    "${WORKSPACE_ROOT}/config/frame_grabber/sensors/ov3660.yaml"
    "${WORKSPACE_ROOT}/config/frame_grabber/sensors/gc0308.yaml"
    "${CMAKE_CURRENT_LIST_DIR}/main/generate_profiles.py")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(webrtc)

# esp32-camera (2.1.6 up to at least 2.2.0) prints a queue-overflow warning
# from its IRAM interrupt handler with the message text as a plain string
# literal, which the linker places in flash. Any flash write (settings save,
# Wi-Fi NVS) stalls the camera task while the interrupts keep queuing events,
# so the queue overflows exactly while flash is unreadable: the ESP32 locks up
# reading that string and the interrupt watchdog resets it, with no panic
# output and no core dump. Build a copy of cam_hal.c with the literals in
# DRAM; the downloaded component stays unmodified for the component manager.
idf_component_get_property(camera_lib espressif__esp32-camera COMPONENT_LIB)
idf_component_get_property(camera_dir espressif__esp32-camera COMPONENT_DIR)
set(camera_hal "${camera_dir}/driver/cam_hal.c")
set(camera_hal_fixed "${CMAKE_BINARY_DIR}/esp32-camera/cam_hal.c")
file(READ "${camera_hal}" camera_hal_text)
set(camera_isr_literals [=[cam_event==CAM_IN_SUC_EOF_EVENT ? "EV-EOF-OVF" : "EV-VSYNC-OVF"]=])
string(FIND "${camera_hal_text}" "${camera_isr_literals}" camera_isr_literals_at)
if(camera_isr_literals_at EQUAL -1)
    message(FATAL_ERROR "esp32-camera changed its ISR overflow warning; check that ll_cam_send_event "
        "keeps every string it prints in DRAM, then update or remove this patch")
endif()
string(REPLACE "${camera_isr_literals}"
    [=[cam_event==CAM_IN_SUC_EOF_EVENT ? DRAM_STR("EV-EOF-OVF") : DRAM_STR("EV-VSYNC-OVF")]=]
    camera_hal_text "${camera_hal_text}")

# The GC0308 sends raw pixels. The direct PSRAM DMA path reports the expected
# raw frame length even when bytes were lost. The internal DMA path checks the
# received size before handing the frame to the JPEG encoder.
set(camera_psram_selection "cam_obj->psram_mode = g_psram_dma_mode;")
string(FIND "${camera_hal_text}" "${camera_psram_selection}" camera_psram_selection_at)
if(camera_psram_selection_at EQUAL -1)
    message(FATAL_ERROR "esp32-camera changed its DMA mode selection; check the GC0308 raw capture path")
endif()
string(REPLACE "${camera_psram_selection}"
    "cam_obj->psram_mode = g_psram_dma_mode && sensor_pid != GC0308_PID;"
    camera_hal_text "${camera_hal_text}")

file(WRITE "${camera_hal_fixed}.new" "${camera_hal_text}")
configure_file("${camera_hal_fixed}.new" "${camera_hal_fixed}" COPYONLY)  # Rewrites only on change.
get_target_property(camera_sources ${camera_lib} SOURCES)
list(TRANSFORM camera_sources REPLACE "^.*/driver/cam_hal\\.c$" "${camera_hal_fixed}")
set_target_properties(${camera_lib} PROPERTIES SOURCES "${camera_sources}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${camera_hal}")
