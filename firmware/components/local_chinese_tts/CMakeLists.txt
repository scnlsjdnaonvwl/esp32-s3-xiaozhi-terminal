idf_component_register(INCLUDE_DIRS "include")
add_prebuilt_library(local_tts_binary "${CMAKE_CURRENT_SOURCE_DIR}/lib/libesp_tts_chinese.a")
add_prebuilt_library(local_voice_binary "${CMAKE_CURRENT_SOURCE_DIR}/lib/libvoice_set_xiaole.a")
target_link_libraries(${COMPONENT_LIB} INTERFACE local_tts_binary local_voice_binary m)
