idf_component_register(
    SRCS 
        "../src/main.cpp"
        "../src/image_preprocessor.cpp"
        "../src/inference_engine.cpp"
    INCLUDE_DIRS 
        "../include"
    REQUIRES 
        esp32-camera 
        esp_timer 
        driver 
        freertos
)

# Enable Xtensa LX7 Vector DSP optimizations for ESP-NN / TFLM
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -DESP_NN -DCONFIG_NN_OPTIMIZED=1)
