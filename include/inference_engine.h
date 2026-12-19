#pragma once

#include <stdint.h>
#include <stddef.h>
#include "app_config.h"

// Forward declaration of TensorFlow Lite types to keep header lean
namespace tflite {
    class Model;
    class MicroInterpreter;
    class MicroOpResolver;
}
struct TfLiteTensor;

class InferenceEngine {
public:
    InferenceEngine();
    ~InferenceEngine();

    /**
     * @brief Initialize TFLite Micro interpreter, tensor arena in PSRAM, and load model.
     * @param mode MODE_DAY_VISION (0) or MODE_NIGHT_VISION (1)
     * @return true on success, false on failure
     */
    bool Init(int mode = ACTIVE_VISION_MODE);

    /**
     * @brief Dynamically hot-swap active model in PSRAM (Day vs Night) without rebooting
     * @param mode MODE_DAY_VISION (0) or MODE_NIGHT_VISION (1)
     * @return true on success
     */
    bool SwitchModel(int mode);

    /**
     * @brief Get currently active vision mode
     */
    int GetCurrentMode() const { return m_current_mode; }

    /**
     * @brief Run INT8 inference on the loaded input tensor.
     * @param metrics Output struct populated with detection results and latencies
     * @return true if inference executed successfully
     */
    bool RunInference(InferenceMetrics &metrics);

    /**
     * @brief Get pointer to input tensor int8 data buffer
     */
    int8_t* GetInputDataPtr();

    /**
     * @brief Get input quantization parameters
     */
    float GetInputScale() const { return m_input_scale; }
    int32_t GetInputZeroPoint() const { return m_input_zero_point; }

    int GetInputWidth() const { return m_input_width; }
    int GetInputHeight() const { return m_input_height; }
    int GetInputChannels() const { return m_input_channels; }

private:
    uint8_t* m_tensor_arena;
    size_t m_arena_size;
    const tflite::Model* m_model;
    tflite::MicroInterpreter* m_interpreter;
    tflite::MicroOpResolver* m_resolver;
    TfLiteTensor* m_input_tensor;
    TfLiteTensor* m_output_tensor;

    float m_input_scale;
    int32_t m_input_zero_point;
    int m_input_width;
    int m_input_height;
    int m_input_channels;
    int m_current_mode;

    void ParseModelOutput(InferenceMetrics &metrics);
};
