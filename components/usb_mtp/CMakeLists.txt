idf_component_register(
    SRCS "usb_mtp.c"
    INCLUDE_DIRS "include"
    REQUIRES
        sd_card
        espressif__esp_tinyusb
    PRIV_REQUIRES
        vfs
)

# esp_tinyusb's tusb_config.h has no MTP switch. Force our MTP settings into
# the TinyUSB library (so usbd.c registers the MTP class driver and
# mtp_device.c is compiled in) and into this component. The class driver only
# claims interfaces of class 6/1/1, so the other USB modes are not affected.
idf_build_get_property(build_components BUILD_COMPONENTS)
if(tinyusb IN_LIST build_components)
    set(tinyusb_name tinyusb)
else()
    set(tinyusb_name espressif__tinyusb)
endif()
idf_component_get_property(tusb_lib ${tinyusb_name} COMPONENT_LIB)

set(mtp_cfg "${CMAKE_CURRENT_LIST_DIR}/tusb_mtp_config.h")
target_compile_options(${tusb_lib} PRIVATE "SHELL:-include ${mtp_cfg}")
target_compile_options(${COMPONENT_LIB} PRIVATE "SHELL:-include ${mtp_cfg}")
