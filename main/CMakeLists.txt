# Catch a missing object model at configure time, before compiling the app.
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/../models/coco320.espdl")
    message(FATAL_ERROR "The object model is missing. Run python3 tools/fetch_model.py from the project root, then build again.")
endif()

# Embed the face cascade and portrait weights that ship with the source.
idf_component_register(
    SRCS "main.cpp" "display.cpp" "vision.cpp"
    EMBED_FILES "../models/facefinder.bin" "../models/starter.bin"
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_uart esp_timer esp_pm nvs_flash esp_psram heap espressif__esp-dl
)

# vision.cpp embeds the COCO weights with .incbin. Recompile it when the weights change.
target_compile_options(${COMPONENT_LIB} PRIVATE "-Wa,-I${CMAKE_CURRENT_LIST_DIR}/../models")
set_property(SOURCE vision.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../models/coco320.espdl")
