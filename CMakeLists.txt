cmake_minimum_required(VERSION 3.16)

# Register extra component directories (e.g., esp32-camera, tflite-micro / esp-nn)
set(EXTRA_COMPONENT_DIRS 
    "components"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32s3_human_dog_detection)
