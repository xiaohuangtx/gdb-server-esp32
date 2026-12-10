# Define source files
set(SOURCES "debug/swd.cc"
            "debug/dap.cc"
            "debug/cortex_m.cc"
            "debug/flash_driver.cc"
            "debug/ram_stub.cc"
            "debug/stm32_flash.cc"
            "debug/stm32_protect.cc"
            "debug/flm_store.cc"
            "debug/flm_flash.cc"
            "debug/flash_programmer.cc"
            "debug/flash_loader.cc"
            "debug/probe.cc"
            "debug/fault_analyzer.cc"
            "debug/fault_monitor.cc"
            "gdb/gdb_server.cc"
            "gdb/gdb_connection.cc"
            "rtt/rtt_server.cc"
            "usb/cmsis_dap.cc"
            "network/wifi_service.cc"
            "network/wifi_store.cc"
            "network/config_portal.cc"
            "network/dns_server.cc"
            "network/tcp_listener.cc"
            "network/access_control.cc"
            "peripherals/button.cc"
            "web/web_server.cc"
            "web/http_utils.cc"
            "application.cc"
            "settings.cc"
            "encoding.cc"
            "text_ring.cc"
            "sent_log.cc"
            "log_buffer.cc"
            "main.cc"
            )

if(CONFIG_USB_DAP_ENABLE)
    list(APPEND SOURCES "usb/usb_dap.cc")
endif()

if(CONFIG_ELAPHURELINK_ENABLE)
    list(APPEND SOURCES "network/elaphure_link.cc")
endif()

if(CONFIG_UART_BRIDGE_ENABLE)
    list(APPEND SOURCES "uart/uart_bridge.cc")
endif()

set(INCLUDE_DIRS "." "debug" "gdb" "rtt" "usb" "network" "peripherals" "web" "uart")

idf_component_register(SRCS ${SOURCES}
                    INCLUDE_DIRS ${INCLUDE_DIRS}
                    EMBED_TXTFILES "web/admin.html" "network/config_portal.html"
                    REQUIRES nvs_flash esp_driver_gpio esp_driver_uart esp_hal_gpio esp_psram esp_wifi esp_netif lwip esp_event esp_timer esp_http_server cjson app_update esp_partition esp_rom
                    )

# Pass the project version to the source code
target_compile_definitions(${COMPONENT_LIB} PRIVATE PROJECT_VERSION="${PROJECT_VER}")
