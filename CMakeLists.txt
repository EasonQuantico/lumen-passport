cmake_minimum_required(VERSION 3.16)

# Lumen Passport does not use these optional ESP-IDF components. Keeping them out
# avoids pulling their git submodules (MQTT, SPIFFS, Unity, CMock, protobuf-c,
# OpenThread) into a firmware that only needs Wi-Fi, BLE and the display stack.
set(EXCLUDE_COMPONENTS mqtt spiffs unity cmock protobuf-c protocomm openthread wifi_provisioning esp_local_ctrl)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(FoloToy-AI-Passport)
