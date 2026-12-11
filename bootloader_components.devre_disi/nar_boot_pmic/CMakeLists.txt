idf_component_register(SRCS "nar_boot_pmic.c"
                       PRIV_REQUIRES hal soc esp_rom log)

# Kanca yalniz NAR ortaminda (sdkconfig.nar_esp32s3) devreye girer; oteki kartlarda bos derlenir.
idf_build_get_property(_sdk SDKCONFIG)
if("${_sdk}" MATCHES "nar_esp32s3")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NAR_BOOT_PMIC=1)
endif()

# Kancalar zayif semboldur; bilesenin baglanmasi icin bu sembol zorlanir.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u bootloader_hooks_include")
