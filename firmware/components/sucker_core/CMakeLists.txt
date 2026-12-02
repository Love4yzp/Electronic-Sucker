if(ESP_PLATFORM)
  idf_component_register(
    SRCS
      "src/controller.cpp"
      "src/protocol.cpp"
    INCLUDE_DIRS
      "include"
  )
else()
  add_library(sucker_core STATIC
    src/controller.cpp
    src/protocol.cpp
  )
  target_include_directories(sucker_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  )
  target_compile_features(sucker_core PUBLIC cxx_std_17)
endif()
