#include "inference_engine.h"
#include "model_data.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"

// TensorFlow Lite Micro Headers
#include <Chirale_TensorFlowLite.h>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

static const char* TAG = "INFERENCE_ENGINE";

InferenceEngine::InferenceEngine()
    : m_tensor_arena(nullptr),
      m_arena_size(TENSOR_ARENA_SIZE),
      m_model(nullptr),
      m_interpreter(nullptr),
      m_resolver(nullptr),
      m_input_tensor(nullptr),
      m_output_tensor(nullptr),
      m_input_scale(1.0f / 255.0f),
      m_input_zero_point(-128),
      m_input_width(MODEL_INPUT_WIDTH),
      m_input_height(MODEL_INPUT_HEIGHT),
      m_input_channels(MODEL_INPUT_CHANNELS) {
}

InferenceEngine::~InferenceEngine() {
    if (m_interpreter) {
        delete m_interpreter;
    }
    if (m_resolver) {
        delete m_resolver;
    }
    if (m_tensor_arena) {
        heap_caps_free(m_tensor_arena);
        m_tensor_arena = nullptr;
    }
}

bool InferenceEngine::Init(int mode) {
    ESP_LOGI(TAG, "Initializing Inference Engine on ESP32-S3...");

    // 1. Allocate Tensor Arena in Octal PSRAM aligned to 16 bytes for Xtensa LX7 Vector instructions (ESP-NN)
    if (!m_tensor_arena) {
        // Adaptively allocate arena: try 2048KB, then 1536KB, 1280KB, 1024KB based on available PSRAM
        const size_t arena_candidates[] = {
            2048 * 1024,
            1536 * 1024,
            1280 * 1024,
            1024 * 1024
        };

        for (size_t target_size : arena_candidates) {
            size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            if (free_psram >= target_size + (96 * 1024)) {
                m_tensor_arena = (uint8_t*)heap_caps_aligned_alloc(16, target_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (m_tensor_arena) {
                    m_arena_size = target_size;
                    break;
                }
            }
        }

        if (!m_tensor_arena) {
            // Last resort: attempt allocation with default m_arena_size
            m_tensor_arena = (uint8_t*)heap_caps_aligned_alloc(16, m_arena_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }

        if (!m_tensor_arena) {
            ESP_LOGE(TAG, "FATAL: Could not allocate %u bytes in PSRAM for Tensor Arena!", (unsigned int)m_arena_size);
            ESP_LOGI(TAG, "Free PSRAM available: %u bytes", (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            return false;
        }
        ESP_LOGI(TAG, "Tensor Arena allocated in Octal PSRAM: %u KB @ %p", 
                 (unsigned int)(m_arena_size / 1024), m_tensor_arena);
    }

    // 2. Register Micro Ops optimized for ESP32-S3 Vector extensions (ESP-NN kernels)
    if (!m_resolver) {
        auto* resolver = new tflite::MicroMutableOpResolver<24>();
        resolver->AddConv2D();
        resolver->AddDepthwiseConv2D();
        resolver->AddAveragePool2D();
        resolver->AddMaxPool2D();
        resolver->AddReshape();
        resolver->AddSoftmax();
        resolver->AddLogistic();
        resolver->AddAdd();
        resolver->AddMul();
        resolver->AddSub();
        resolver->AddPad();
        resolver->AddRelu();
        resolver->AddRelu6();
        resolver->AddFullyConnected();
        resolver->AddMean();
        resolver->AddQuantize();
        resolver->AddDequantize();
        m_resolver = resolver;
    }

    return SwitchModel(mode);
}

bool InferenceEngine::SwitchModel(int mode) {
    if (m_interpreter) {
        delete m_interpreter;
        m_interpreter = nullptr;
    }

    const unsigned char* model_bytes = (mode == MODE_NIGHT_VISION) ? g_model_data_night : g_model_data_day;
    const char* mode_name = (mode == MODE_NIGHT_VISION) ? "NIGHT-VISION (NoIR)" : "DAY-VISION (RGB)";

    ESP_LOGI(TAG, "Hot-swapping active model to: %s...", mode_name);

    m_model = tflite::GetModel(model_bytes);
    if (!m_model || m_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Model schema version mismatch or invalid pointer for %s!", mode_name);
        return false;
    }

    m_interpreter = new tflite::MicroInterpreter(
        m_model, *m_resolver, m_tensor_arena, m_arena_size
    );

    TfLiteStatus allocate_status = m_interpreter->AllocateTensors();
    if (allocate_status != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors() failed for %s! Arena size: %u KB.", mode_name, (unsigned int)(m_arena_size / 1024));
        return false;
    }

    m_input_tensor = m_interpreter->input(0);
    m_output_tensor = m_interpreter->output(0);
    if (!m_input_tensor || !m_output_tensor) {
        ESP_LOGE(TAG, "Failed to get tensor pointers for %s.", mode_name);
        return false;
    }

    m_input_scale = m_input_tensor->params.scale;
    m_input_zero_point = m_input_tensor->params.zero_point;

    if (m_input_tensor->dims->size == 4) {
        m_input_height = m_input_tensor->dims->data[1];
        m_input_width = m_input_tensor->dims->data[2];
        m_input_channels = m_input_tensor->dims->data[3];
    }

    m_current_mode = mode;
    ESP_LOGI(TAG, "Successfully loaded %s into PSRAM! (Arena used: %u KB, Tensor: %dx%dx%d)",
             mode_name, (unsigned int)(m_interpreter->arena_used_bytes() / 1024),
             m_input_width, m_input_height, m_input_channels);
    return true;
}

int8_t* InferenceEngine::GetInputDataPtr() {
    return m_input_tensor ? m_input_tensor->data.int8 : nullptr;
}

bool InferenceEngine::RunInference(InferenceMetrics &metrics) {
    if (!m_interpreter) {
        return false;
    }

    int64_t start_time = esp_timer_get_time();

    TfLiteStatus invoke_status = m_interpreter->Invoke();
    int64_t end_time = esp_timer_get_time();

    metrics.inference_time_ms = (uint32_t)((end_time - start_time) / 1000);

    if (invoke_status != kTfLiteOk) {
        ESP_LOGE(TAG, "Inference invoke failed with code %d", invoke_status);
        return false;
    }

    ParseModelOutput(metrics);
    return true;
}

void InferenceEngine::ParseModelOutput(InferenceMetrics &metrics) {
    metrics.result = DETECTION_NONE;
    metrics.human_confidence = 0.0f;
    metrics.dog_confidence   = 0.0f;
    metrics.tiger_confidence = 0.0f;
    metrics.bear_confidence  = 0.0f;

    if (!m_output_tensor) return;

    const float out_scale = m_output_tensor->params.scale;
    const int32_t out_zero_point = m_output_tensor->params.zero_point;
    const int num_dims = m_output_tensor->dims->size;

    auto dequantize = [&](int8_t q) -> float {
        return ((float)q - (float)out_zero_point) * out_scale;
    };

    int num_elements = 1;
    for (int i = 0; i < num_dims; ++i) {
        num_elements *= m_output_tensor->dims->data[i];
    }

    if (num_elements == 2) {
        const int8_t* out_data = m_output_tensor->data.int8;
        // out_data[0] = Not-Person score, out_data[1] = Person score
        float not_person_score = ((float)out_data[0] - (float)out_zero_point) * out_scale;
        float person_score     = ((float)out_data[1] - (float)out_zero_point) * out_scale;

        if (out_scale <= 0.0f) {
            not_person_score = (float)out_data[0];
            person_score     = (float)out_data[1];
        }

        float total = not_person_score + person_score;
        float person_prob = 0.0f;
        if (out_scale > 0.0f && total > 0.001f) {
            // Already softmax-quantized (official person_detect model)
            person_prob = person_score / total;
        } else {
            // Raw logits
            float diff = person_score - not_person_score;
            diff = std::min(20.0f, std::max(-20.0f, diff));
            person_prob = 1.0f / (1.0f + expf(-diff));
        }

        metrics.human_confidence = std::max(0.0f, std::min(1.0f, person_prob));
        metrics.dog_confidence   = 0.0f;
        metrics.tiger_confidence = 0.0f;
        metrics.bear_confidence  = 0.0f;
    } else if (num_dims == 2) {
        const int classes = m_output_tensor->dims->data[1];
        const int8_t* out_data = m_output_tensor->data.int8;

        if (classes >= 5) {
            // Multi-class: [0: Background, 1: Human, 2: Dog, 3: Tiger, 4: Bear]
            float c_scores[5];
            float sum = 0.0f;
            for (int c = 0; c < 5; ++c) {
                c_scores[c] = dequantize(out_data[c]);
                if (c_scores[c] < 0.0f) c_scores[c] = 0.0f;
                sum += c_scores[c];
            }
            if (sum > 0.001f) {
                float bg_conf = c_scores[0] / sum;
                metrics.human_confidence = c_scores[1] / sum;
                metrics.dog_confidence   = c_scores[2] / sum;
                metrics.tiger_confidence = c_scores[3] / sum;
                metrics.bear_confidence  = c_scores[4] / sum;

                // If Background is the strongest class, suppress weak false positives
                if (bg_conf >= metrics.human_confidence &&
                    bg_conf >= metrics.dog_confidence &&
                    bg_conf >= metrics.tiger_confidence &&
                    bg_conf >= metrics.bear_confidence) {
                    metrics.human_confidence *= 0.5f;
                    metrics.dog_confidence   *= 0.5f;
                    metrics.tiger_confidence *= 0.5f;
                    metrics.bear_confidence  *= 0.5f;
                }
            }
        } else if (classes >= 3) {
            metrics.human_confidence = dequantize(out_data[1]);
            metrics.dog_confidence   = dequantize(out_data[2]);
        }
    } else if (num_dims == 4) {
        // Grid-based FOMO model [1, grid_h, grid_w, num_classes]
        const int grid_h = m_output_tensor->dims->data[1];
        const int grid_w = m_output_tensor->dims->data[2];
        const int classes = m_output_tensor->dims->data[3];
        const int8_t* out_data = m_output_tensor->data.int8;

        for (int i = 0; i < grid_h * grid_w; ++i) {
            const int offset = i * classes;
            if (classes > 1) {
                float conf = dequantize(out_data[offset + 1]);
                if (conf > metrics.human_confidence) metrics.human_confidence = conf;
            }
            if (classes > 2) {
                float conf = dequantize(out_data[offset + 2]);
                if (conf > metrics.dog_confidence) metrics.dog_confidence = conf;
            }
            if (classes > 3) {
                float conf = dequantize(out_data[offset + 3]);
                if (conf > metrics.tiger_confidence) metrics.tiger_confidence = conf;
            }
            if (classes > 4) {
                float conf = dequantize(out_data[offset + 4]);
                if (conf > metrics.bear_confidence) metrics.bear_confidence = conf;
            }
        }
    }

    // Multi-class Argmax Decision Rule:
    // Select the class with the highest confidence, provided it meets the detection threshold
    float max_conf = 0.0f;
    DetectionResult best_class = DETECTION_NONE;

    if (metrics.human_confidence >= CONFIDENCE_THRESHOLD_HUMAN && metrics.human_confidence > max_conf) {
        max_conf = metrics.human_confidence;
        best_class = DETECTION_HUMAN;
    }
    if (metrics.dog_confidence >= CONFIDENCE_THRESHOLD_DOG && metrics.dog_confidence > max_conf) {
        max_conf = metrics.dog_confidence;
        best_class = DETECTION_DOG;
    }
    if (metrics.tiger_confidence >= CONFIDENCE_THRESHOLD_TIGER && metrics.tiger_confidence > max_conf) {
        max_conf = metrics.tiger_confidence;
        best_class = DETECTION_TIGER;
    }
    if (metrics.bear_confidence >= CONFIDENCE_THRESHOLD_BEAR && metrics.bear_confidence > max_conf) {
        max_conf = metrics.bear_confidence;
        best_class = DETECTION_BEAR;
    }

    metrics.result = best_class;
}
