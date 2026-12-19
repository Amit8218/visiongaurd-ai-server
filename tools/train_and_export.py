#!/usr/bin/env python3
"""
Edge AI Night/IR Vision Training & Export Pipeline for ESP32-S3 (Xtensa LX7 ESP-NN)
Multi-Class Body & Silhouette Detection: Human, Dog, Tiger, Bear (+ Background)

Optimized for:
- Low-light & NoIR (Infrared 850nm/940nm) monochrome conditions
- Color-independent silhouette, edge, and texture feature extraction
- Full INT8 Post-Training Quantization (-128 to 127) for ESP32-S3 SIMD vector ops
- Output format: 96x96x3 (Grayscale replicated across RGB channels for 100% ESP-NN compatibility)
"""

import os
import sys
import glob
import numpy as np
import tensorflow as tf
from tensorflow.keras import layers, models

CLASSES = ["BACKGROUND", "HUMAN", "DOG", "TIGER", "BEAR"]
NUM_CLASSES = len(CLASSES)
IMG_SIZE = 96
NUM_CHANNELS = 3

# -----------------------------------------------------------------------------
# 1. NoIR Night-Vision Simulation & Augmentation Transform
# -----------------------------------------------------------------------------
def apply_night_ir_transform(img):
    """
    Simulates NoIR camera characteristics:
    - Grayscale / monochrome conversion (removes daylight color dependency)
    - IR spotlight vignetting (bright center, rapid falloff at edges)
    - High-contrast shadows
    - Low-light CMOS sensor noise
    """
    # 1. Convert to grayscale luminance: Y = 0.299R + 0.587G + 0.114B
    gray = 0.299 * img[:, :, 0] + 0.587 * img[:, :, 1] + 0.114 * img[:, :, 2]
    
    # 2. Add IR spotlight vignetting (radial falloff from center)
    y, x = np.ogrid[:IMG_SIZE, :IMG_SIZE]
    center_y, center_x = IMG_SIZE / 2.0, IMG_SIZE / 2.0
    dist_from_center = np.sqrt((x - center_x)**2 + (y - center_y)**2)
    max_dist = np.sqrt(center_x**2 + center_y**2)
    vignette = 1.0 - 0.45 * (dist_from_center / max_dist)**1.5
    vignette = np.clip(vignette, 0.2, 1.0)
    gray = gray * vignette

    # 3. Dynamic contrast stretch (simulates auto-gain AGC in dark environments)
    contrast_factor = np.random.uniform(1.1, 1.5)
    gray = np.clip((gray - 0.3) * contrast_factor + 0.3, 0.0, 1.0)

    # 4. Sensor grain / Poisson-Gaussian noise
    noise = np.random.normal(0.0, np.random.uniform(0.02, 0.06), (IMG_SIZE, IMG_SIZE))
    gray = np.clip(gray + noise, 0.0, 1.0)

    # Replicate into 3 identical channels (R=G=B) for seamless MobileNet input
    out = np.stack([gray, gray, gray], axis=-1).astype(np.float32)
    return out

# -----------------------------------------------------------------------------
# 2. Synthetic Night/IR Data Generator (Shape & Silhouette Focused)
# -----------------------------------------------------------------------------
def generate_synthetic_night_samples(num_samples=800):
    """
    Generates synthetic silhouette and edge-focused training samples for
    situations where real IR night datasets are limited.
    """
    np.random.seed(42)
    images = np.zeros((num_samples, IMG_SIZE, IMG_SIZE, NUM_CHANNELS), dtype=np.float32)
    labels = np.zeros((num_samples, NUM_CLASSES), dtype=np.float32)

    samples_per_class = num_samples // NUM_CLASSES

    for idx in range(num_samples):
        cls = idx // samples_per_class
        if cls >= NUM_CLASSES:
            cls = NUM_CLASSES - 1
        labels[idx, cls] = 1.0

        # Base background with ambient low light
        base_val = np.random.uniform(0.05, 0.25)
        raw_img = np.full((IMG_SIZE, IMG_SIZE, NUM_CHANNELS), base_val, dtype=np.float32)

        y_indices, x_indices = np.ogrid[:IMG_SIZE, :IMG_SIZE]

        if cls == 0:  # Background: Foliage, uneven ground, walls, IR noise
            grad = np.linspace(0.05, 0.35, IMG_SIZE).reshape(IMG_SIZE, 1, 1)
            raw_img = raw_img * 0.5 + grad * 0.5

        elif cls == 1:  # Human: Vertical torso silhouette, head, limbs
            cx = np.random.randint(35, 60)
            cy = np.random.randint(45, 65)
            # Torso
            torso_mask = ((x_indices - cx) ** 2 / 160 + (y_indices - cy) ** 2 / 700) < 1.0
            raw_img[torso_mask] += np.random.uniform(0.35, 0.6)
            # Head
            head_mask = ((x_indices - cx) ** 2 / 70 + (y_indices - (cy - 30)) ** 2 / 70) < 1.0
            raw_img[head_mask] += np.random.uniform(0.35, 0.6)

        elif cls == 2:  # Dog: Quadruped silhouette, snout, ears, tail, low to ground
            cx = np.random.randint(35, 60)
            cy = np.random.randint(55, 75)
            # Horizontal body
            body_mask = ((x_indices - cx) ** 2 / 600 + (y_indices - cy) ** 2 / 200) < 1.0
            raw_img[body_mask] += np.random.uniform(0.3, 0.55)
            # Snout & ears
            head_mask = ((x_indices - (cx + 20)) ** 2 / 80 + (y_indices - (cy - 12)) ** 2 / 80) < 1.0
            raw_img[head_mask] += np.random.uniform(0.3, 0.55)
            # Tapetum lucidum (eye shine under IR)
            if np.random.rand() > 0.3:
                eye_y, eye_x = max(0, cy - 14), min(IMG_SIZE - 1, cx + 24)
                raw_img[eye_y:eye_y+2, eye_x:eye_x+2] = 1.0

        elif cls == 3:  # Tiger: Large muscular feline body with sharp contrast stripe silhouettes
            cx = np.random.randint(35, 60)
            cy = np.random.randint(50, 70)
            body_mask = ((x_indices - cx) ** 2 / 850 + (y_indices - cy) ** 2 / 380) < 1.0
            raw_img[body_mask] += np.random.uniform(0.45, 0.7)
            # High-contrast vertical black stripes cutting through the body
            stripe_freq = np.random.randint(6, 10)
            x_stripe = np.sin(np.linspace(0, stripe_freq * np.pi, IMG_SIZE)) > 0.4
            for c in range(IMG_SIZE):
                if x_stripe[c]:
                    raw_img[body_mask & (x_indices == c), :] *= 0.2
            # Feline eye shine
            if np.random.rand() > 0.2:
                eye_y, eye_x = max(0, cy - 16), min(IMG_SIZE - 1, cx + 30)
                raw_img[eye_y:eye_y+2, eye_x:eye_x+2] = 1.0

        elif cls == 4:  # Bear: Bulky heavy rounded mass, distinct thick shoulder hump
            cx = np.random.randint(35, 60)
            cy = np.random.randint(50, 70)
            # Heavy bulky body
            mass_mask = ((x_indices - cx) ** 2 / 1000 + (y_indices - cy) ** 2 / 650) < 1.0
            # Shoulder hump
            hump_mask = ((x_indices - (cx - 15)) ** 2 / 300 + (y_indices - (cy - 20)) ** 2 / 200) < 1.0
            raw_img[mass_mask | hump_mask] += np.random.uniform(0.2, 0.5)

        raw_img = np.clip(raw_img, 0.0, 1.0)
        # Apply NoIR IR night physics transform
        images[idx] = apply_night_ir_transform(raw_img)

    return images, labels

# -----------------------------------------------------------------------------
# 3. Model Architecture: MobileNetV2 alpha=0.35 (5 Classes, SIMD Optimized)
# -----------------------------------------------------------------------------
def build_detector_model(input_shape=(IMG_SIZE, IMG_SIZE, NUM_CHANNELS), num_classes=NUM_CLASSES):
    base_model = tf.keras.applications.MobileNetV2(
        input_shape=input_shape,
        alpha=0.35,
        include_top=False,
        weights='imagenet'
    )

    base_model.trainable = True
    for layer in base_model.layers[:-20]:
        layer.trainable = False

    x = base_model.output
    x = layers.GlobalAveragePooling2D(name='global_avg_pool')(x)
    x = layers.Dropout(0.25, name='head_dropout')(x)
    x = layers.Dense(64, activation='relu', name='dense_feature')(x)
    output = layers.Dense(num_classes, activation='softmax', name='class_probabilities')(x)

    model = models.Model(inputs=base_model.input, outputs=output, name='edge_night_vision_guard')
    return model

# -----------------------------------------------------------------------------
# 4. INT8 Post-Training Quantization (PTQ)
# -----------------------------------------------------------------------------
def export_int8_tflite(keras_model, output_tflite_path="model_quant_int8.tflite"):
    calib_images, _ = generate_synthetic_night_samples(num_samples=200)

    def representative_dataset_gen():
        for i in range(len(calib_images)):
            sample = calib_images[i:i+1].astype(np.float32)
            yield [sample]

    converter = tf.lite.TFLiteConverter.from_keras_model(keras_model)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = representative_dataset_gen

    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = tf.int8
    converter.inference_output_type = tf.int8

    tflite_quant_model = converter.convert()

    with open(output_tflite_path, "wb") as f:
        f.write(tflite_quant_model)

    print(f"[+] INT8 TFLite model exported successfully: {output_tflite_path} ({len(tflite_quant_model):,} bytes)")
    return tflite_quant_model

# -----------------------------------------------------------------------------
# 5. C Header Generation (Aligned to 16 bytes for Xtensa LX7 SIMD)
# -----------------------------------------------------------------------------
def convert_tflite_to_c_header(tflite_path, output_header_paths):
    with open(tflite_path, "rb") as f:
        data = f.read()

    lines = [
        "#pragma once\n",
        "#include <stdint.h>\n",
        "#include <stddef.h>\n\n",
        "// Multi-Class Detection Model: [0: None, 1: Human, 2: Dog, 3: Tiger, 4: Bear]\n",
        "// Optimized for Night / NoIR (Infrared) Vision on ESP32-S3\n",
        "// Aligned to 16 bytes for ESP32-S3 Xtensa LX7 Vector Extension (ESP-NN SIMD)\n",
        "alignas(16) const unsigned char g_model_data[] = {\n"
    ]

    for i, byte in enumerate(data):
        if i % 12 == 0:
            lines.append("    ")
        lines.append(f"0x{byte:02x}, ")
        if (i + 1) % 12 == 0:
            lines.append("\n")

    if len(data) % 12 != 0:
        lines.append("\n")

    lines.append("};\n\n")
    lines.append(f"const size_t g_model_data_len = {len(data)};\n")

    content = "".join(lines)
    for path in output_header_paths:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, "w") as f:
            f.write(content)
        print(f"[+] Updated C header: {path}")

# -----------------------------------------------------------------------------
# Main Execution
# -----------------------------------------------------------------------------
if __name__ == "__main__":
    print(f"[*] Initializing Edge Night/IR Detector for {NUM_CLASSES} classes: {CLASSES}...")
    model = build_detector_model()

    model.compile(
        optimizer=tf.keras.optimizers.Adam(learning_rate=0.001),
        loss='categorical_crossentropy',
        metrics=['accuracy']
    )

    print("[*] Generating domain Night/IR training & calibration samples...")
    X_train, y_train = generate_synthetic_night_samples(num_samples=850)

    print("[*] Fine-tuning classification head for Night/NoIR silhouettes...")
    model.fit(
        X_train, y_train,
        epochs=12,
        batch_size=32,
        verbose=1,
        shuffle=True
    )

    tflite_file = os.path.join(os.path.dirname(__file__), "..", "model_quant_int8.tflite")
    print(f"\n[*] Quantizing model to INT8: {tflite_file}...")
    export_int8_tflite(model, tflite_file)

    header_targets = [
        os.path.join(os.path.dirname(__file__), "..", "include", "model_data.h"),
        os.path.join(os.path.dirname(__file__), "..", "esp32s3_human_dog_detection", "model_data.h")
    ]
    print(f"\n[*] Generating 16-byte aligned C headers...")
    convert_tflite_to_c_header(tflite_file, header_targets)

    print("\n[SUCCESS] Night/IR Model training and export complete for Human, Dog, Tiger, and Bear!")
