set(TOPIC4_DIR "/home/zou/project/os-course-design-topic4/firmware")
set(GPIO_MQTT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/gpio_mqtt_sample")
set(WIFI_CONN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tcp_server/wifi")

set(TOPIC4_SOURCES_LIST
    ${WIFI_CONN_DIR}/wifi_connect.c
    ${TOPIC4_DIR}/topic4_vibration.c
    ${TOPIC4_DIR}/topic4_mqtt.c
    ${TOPIC4_DIR}/topic4_main.c
)

set(TOPIC4_HEADER_LIST
    ${TOPIC4_DIR}
    ${GPIO_MQTT_DIR}
    ${WIFI_CONN_DIR}
)

list(APPEND SOURCES ${TOPIC4_SOURCES_LIST})
list(APPEND PUBLIC_HEADER ${TOPIC4_HEADER_LIST})
