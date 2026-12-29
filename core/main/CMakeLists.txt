set(REPO ${CMAKE_CURRENT_LIST_DIR}/../..)
idf_component_register(
    SRCS "main.c"
         "encoder.c"
         "storage.c"
         "strips.c"
         "${REPO}/core/app/odometer.c"
         "${REPO}/core/app/core_link.c"
         "${REPO}/core/app/sk9822.c"
         "${REPO}/core/app/render.c"
         "${REPO}/dash/app/preset_ram.c"
         "${REPO}/common/src/up_proto.c"
         "${REPO}/common/src/up_lights.c"
    INCLUDE_DIRS "." "${REPO}/core/app" "${REPO}/dash/app" "${REPO}/common/include"
    PRIV_REQUIRES esp_driver_uart esp_driver_pcnt esp_driver_gpio esp_driver_spi esp_driver_gptimer esp_timer nvs_flash
)

# Built-in presets from presets/ (ADR 0013), as in the dash firmware
file(GLOB PRESET_FILES CONFIGURE_DEPENDS ${REPO}/presets/patterns/*.json ${REPO}/presets/overlays/*.json)
set(PRESETS_C ${CMAKE_CURRENT_BINARY_DIR}/presets_builtin.c)
add_custom_command(
    OUTPUT ${PRESETS_C}
    COMMAND ${PYTHON} ${REPO}/tools/gen_presets.py ${REPO}/presets ${PRESETS_C}
    DEPENDS ${PRESET_FILES} ${REPO}/tools/gen_presets.py
    COMMENT "Generating built-in presets")
target_sources(${COMPONENT_LIB} PRIVATE ${PRESETS_C})
