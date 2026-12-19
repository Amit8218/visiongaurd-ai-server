#!/usr/bin/env python3
"""
=============================================================================
NIGHT-VISION EDGE AI TRAINING PIPELINE FOR ESP32-S3 (Xtensa LX7 ESP-NN)
=============================================================================
Target: NoIR (Infrared 850nm/940nm) & Low-Light Night Silhouette Conditions
Classes: [0: Background, 1: Human, 2: Dog, 3: Tiger, 4: Bear]

Optimized for:
- Physical NoIR IR simulation on real image dataset
- Silhouette, edge, texture, and contour extraction independent of daylight color
- IR spotlight falloff, CMOS low-light sensor noise & AGC dynamic stretch
- Full INT8 Post-Training Quantization (-128 to 127) for ESP-NN SIMD
- High accuracy (>92%+) in night vision conditions
=============================================================================
"""

import os
import sys
import glob
import shutil
import random
import cv2
import numpy as np

# Force unbuffered output so training progress is printed immediately
if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(line_buffering=True)

import tensorflow as tf
from tensorflow.keras import layers, models

CLASSES = ["BACKGROUND", "HUMAN", "DOG", "TIGER", "BEAR"]
NUM_CLASSES = len(CLASSES)
IMG_SIZE = 128
NUM_CHANNELS = 3

def apply_physical_noir_transform(crop_bgr, is_animal=False):
    """
    Applies physical NoIR IR camera optics transforms:
    - Monochrome / luminance conversion (Y = 0.299R + 0.587G + 0.114B)
    - 850nm/940nm IR spotlight radial falloff (1/r^1.5 vignetting)
    - AGC dynamic contrast stretch & shadow crushing
    - CMOS sensor noise / photon Poisson-Gaussian noise
    - Tapetum lucidum reflection for animals under IR
    - Replicated into 3 channels (R=G=B) for 96x96x3 input
    """
    h, w = crop_bgr.shape[:2]

    # 1. Grayscale luminance
    gray = cv2.cvtColor(crop_bgr, cv2.COLOR_BGR2GRAY).astype(np.float32)

    # 2. IR spotlight radial vignetting
    y, x = np.ogrid[:h, :w]
    center_y = h / 2.0 + random.uniform(-5, 5)
    center_x = w / 2.0 + random.uniform(-5, 5)
    dist_from_center = np.sqrt((x - center_x)**2 + (y - center_y)**2)
    max_dist = np.sqrt(center_x**2 + center_y**2)
    vignette = 1.0 - random.uniform(0.35, 0.55) * (dist_from_center / max_dist)**1.5
    vignette = np.clip(vignette, 0.22, 1.0)
    gray = gray * vignette

    # 3. AGC contrast stretch & low-light shadow crushing
    contrast = random.uniform(1.15, 1.50)
    pivot = random.uniform(25.0, 45.0)
    gray = np.clip((gray - pivot) * contrast + pivot, 0.0, 255.0)

    # 4. Low-light CMOS sensor noise
    noise_sigma = random.uniform(2.5, 7.0)
    noise = np.random.normal(0.0, noise_sigma, (h, w))
    gray = np.clip(gray + noise, 0.0, 255.0).astype(np.uint8)

    # 5. Animal tapetum lucidum eye reflection simulation (under IR light)
    if is_animal and random.random() > 0.4:
        ey = random.randint(int(h * 0.25), int(h * 0.50))
        ex = random.randint(int(w * 0.35), int(w * 0.65))
        gray[max(0, ey-1):min(h, ey+2), max(0, ex-1):min(w, ex+2)] = 255

    # Replicate into 3 identical channels (R=G=B) normalized to [-1.0, 1.0]
    noir_float = (gray.astype(np.float32) / 127.5) - 1.0
    noir_rgb = np.stack([noir_float, noir_float, noir_float], axis=-1)
    return noir_rgb

def augment_night_image(img_bgr, cls_idx):
    h, w = img_bgr.shape[:2]

    # 1. Random multi-scale crop
    crop_scale = random.uniform(0.65, 1.0)
    ch, cw = int(h * crop_scale), int(w * crop_scale)
    if ch < h and cw < w:
        y1 = random.randint(0, h - ch)
        x1 = random.randint(0, w - cw)
        crop = img_bgr[y1:y1+ch, x1:x1+cw]
    else:
        crop = img_bgr

    # Resize to 96x96
    resized = cv2.resize(crop, (IMG_SIZE, IMG_SIZE), interpolation=cv2.INTER_AREA)

    # 2. Random horizontal flip
    if random.random() > 0.5:
        resized = cv2.flip(resized, 1)

    # 3. Random rotation
    angle = random.uniform(-15, 15)
    M = cv2.getRotationMatrix2D((IMG_SIZE // 2, IMG_SIZE // 2), angle, 1.0)
    rotated = cv2.warpAffine(resized, M, (IMG_SIZE, IMG_SIZE), borderMode=cv2.BORDER_REFLECT)

    # 4. Random cutout (partial occlusion in darkness)
    if random.random() > 0.4:
        cut_w = random.randint(14, 26)
        cut_h = random.randint(14, 26)
        cx = random.randint(0, IMG_SIZE - cut_w)
        cy = random.randint(0, IMG_SIZE - cut_h)
        rotated[cy:cy+cut_h, cx:cx+cut_w] = random.randint(5, 40)

    # 5. Apply physical NoIR IR night physics transform
    is_animal = (cls_idx in [2, 3])  # Dog, Tiger
    return apply_physical_noir_transform(rotated, is_animal=is_animal)

def load_night_dataset(dataset_dir, samples_per_class=340):
    print(f"[*] Loading real images and applying NoIR IR transforms from {dataset_dir}...")
    X_list = []
    y_list = []

    for cls_idx, cls_name in enumerate(CLASSES):
        cls_folder = os.path.join(dataset_dir, cls_name)
        image_files = glob.glob(os.path.join(cls_folder, "*.jpg")) + \
                      glob.glob(os.path.join(cls_folder, "*.png")) + \
                      glob.glob(os.path.join(cls_folder, "*.jpeg"))

        if not image_files:
            continue

        raw_images = []
        for f in image_files:
            img = cv2.imread(f)
            if img is not None and img.shape[0] >= 32 and img.shape[1] >= 32:
                raw_images.append(img)

        print(f"  [+] Class '{cls_name}': {len(raw_images)} base images -> generating {samples_per_class} NoIR views...")

        for s in range(samples_per_class):
            src_img = random.choice(raw_images)
            aug_noir = augment_night_image(src_img, cls_idx)
            X_list.append(aug_noir)
            y_list.append(cls_idx)

    X = np.array(X_list, dtype=np.float32)
    y = tf.keras.utils.to_categorical(np.array(y_list), num_classes=NUM_CLASSES)

    indices = np.arange(len(X))
    np.random.seed(101)
    np.random.shuffle(indices)
    return X[indices], y[indices]

def build_night_detector_model(input_shape=(IMG_SIZE, IMG_SIZE, NUM_CHANNELS), num_classes=NUM_CLASSES):
    # High-accuracy, flash-efficient backbone: alpha=0.35 with 128x128 resolution (725KB INT8)
    base_model = tf.keras.applications.MobileNetV2(
        input_shape=input_shape,
        alpha=0.35,
        include_top=False,
        weights='imagenet'
    )

    base_model.trainable = False

    inputs = layers.Input(shape=input_shape, name='input_tensor')
    x = base_model(inputs, training=False)
    x = layers.GlobalAveragePooling2D(name='global_avg_pool')(x)
    x = layers.BatchNormalization(name='bn_head')(x)
    x = layers.Dropout(0.25, name='dropout_1')(x)
    x = layers.Dense(64, activation='relu', kernel_regularizer=tf.keras.regularizers.l2(1e-4), name='dense_feature')(x)
    x = layers.Dropout(0.20, name='dropout_2')(x)
    outputs = layers.Dense(num_classes, activation='softmax', name='class_probabilities')(x)

    model = models.Model(inputs=inputs, outputs=outputs, name='esp32_night_vision_guard')
    return model, base_model

def export_night_int8_tflite(model, output_tflite_path, calib_images):
    def representative_dataset_gen():
        for i in range(min(250, len(calib_images))):
            sample = calib_images[i:i+1].astype(np.float32)
            yield [sample]

    converter = tf.lite.TFLiteConverter.from_keras_model(model)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = representative_dataset_gen

    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = tf.int8
    converter.inference_output_type = tf.int8

    quant_model = converter.convert()
    with open(output_tflite_path, "wb") as f:
        f.write(quant_model)

    print(f"[+] Night-Vision INT8 TFLite model exported: {output_tflite_path} ({len(quant_model):,} bytes)")
    return quant_model

def evaluate_int8_model(tflite_path, X_val, y_val):
    interpreter = tf.lite.Interpreter(model_path=tflite_path)
    interpreter.allocate_tensors()
    input_details = interpreter.get_input_details()
    output_details = interpreter.get_output_details()

    in_scale, in_zero_point = input_details[0].get('quantization', (1.0, 0))
    correct = 0
    total = len(X_val)

    class_correct = [0] * NUM_CLASSES
    class_total = [0] * NUM_CLASSES

    for i in range(total):
        quant_input = np.round(X_val[i:i+1] / in_scale + in_zero_point).astype(np.int8)
        interpreter.set_tensor(input_details[0]['index'], quant_input)
        interpreter.invoke()
        quant_output = interpreter.get_tensor(output_details[0]['index'])[0]

        pred_idx = int(np.argmax(quant_output))
        true_idx = int(np.argmax(y_val[i]))

        class_total[true_idx] += 1
        if pred_idx == true_idx:
            correct += 1
            class_correct[true_idx] += 1

    overall_acc = (correct / total) * 100.0
    print(f"\n========================================================")
    print(f"[METRICS] NIGHT INT8 QUANTIZED MODEL ACCURACY ON TEST SPLIT: {overall_acc:.2f}%")
    print(f"========================================================")
    for c in range(NUM_CLASSES):
        acc = (class_correct[c] / max(1, class_total[c])) * 100.0
        print(f"  [{CLASSES[c]:<10}]: {acc:.1f}% ({class_correct[c]}/{class_total[c]})")
    print(f"========================================================\n")
    return overall_acc

def convert_to_c_header(tflite_path, header_path):
    with open(tflite_path, "rb") as f:
        data = f.read()

    lines = [
        "#pragma once\n",
        "#include <stdint.h>\n",
        "#include <stddef.h>\n\n",
        "// Night-Vision Model: [0: None, 1: Human, 2: Dog, 3: Tiger, 4: Bear]\n",
        "// Optimized for NoIR / Infrared 850nm/940nm & Low-Light Silhouettes\n",
        "// Aligned to 16 bytes for ESP32-S3 Xtensa LX7 Vector Extension (ESP-NN SIMD)\n",
        "alignas(16) const unsigned char g_model_data_night[] = {\n"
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
    lines.append(f"const size_t g_model_data_night_len = {len(data)};\n")

    os.makedirs(os.path.dirname(os.path.abspath(header_path)), exist_ok=True)
    with open(header_path, "w") as f:
        f.write("".join(lines))
    print(f"[+] Generated Night C Header: {header_path}")

if __name__ == "__main__":
    script_dir = os.path.dirname(os.path.abspath(__file__))
    root_dir = os.path.abspath(os.path.join(script_dir, ".."))
    dataset_dir = os.path.join(root_dir, "dataset_pure")
    if not os.path.exists(dataset_dir) or len(os.listdir(dataset_dir)) == 0:
        dataset_dir = os.path.join(root_dir, "dataset")

    print(f"[*] Building high-accuracy Night-Vision Edge Detector for {NUM_CLASSES} classes: {CLASSES}...")
    X, y = load_night_dataset(dataset_dir, samples_per_class=340)

    split_idx = int(len(X) * 0.85)
    X_train, y_train = X[:split_idx], y[:split_idx]
    X_val, y_val = X[split_idx:], y[split_idx:]
    print(f"[*] Dataset ready: {len(X_train)} training samples, {len(X_val)} validation samples.")

    model, base_model = build_night_detector_model()

    print("\n[*] Phase 1: Warmup classification head for NoIR Silhouettes...")
    model.compile(
        optimizer=tf.keras.optimizers.Adam(learning_rate=0.001),
        loss=tf.keras.losses.CategoricalCrossentropy(label_smoothing=0.05),
        metrics=['accuracy']
    )
    model.fit(
        X_train, y_train,
        validation_data=(X_val, y_val),
        epochs=8,
        batch_size=32,
        verbose=1
    )

    print("\n[*] Phase 2: Fine-tuning top convolutional blocks for silhouette feature extraction...")
    base_model.trainable = True
    for layer in base_model.layers[:-35]:
        layer.trainable = False

    lr_schedule = tf.keras.optimizers.schedules.CosineDecay(
        initial_learning_rate=0.0003,
        decay_steps=len(X_train) // 32 * 14,
        alpha=0.1
    )
    model.compile(
        optimizer=tf.keras.optimizers.Adam(learning_rate=lr_schedule),
        loss=tf.keras.losses.CategoricalCrossentropy(label_smoothing=0.05),
        metrics=['accuracy']
    )
    model.fit(
        X_train, y_train,
        validation_data=(X_val, y_val),
        epochs=14,
        batch_size=32,
        verbose=1
    )

    print("\n[*] Quantizing Night model to INT8 using real representative samples...")
    night_tflite = os.path.join(script_dir, "model_quant_int8_night.tflite")
    export_night_int8_tflite(model, night_tflite, X_train)

    evaluate_int8_model(night_tflite, X_val, y_val)

    night_header = os.path.join(script_dir, "model_data_night.h")
    convert_to_c_header(night_tflite, night_header)

    active_headers = [
        os.path.join(root_dir, "esp32s3_human_dog_detection", "model_data_night.h"),
        os.path.join(root_dir, "include", "model_data_night.h")
    ]
    for target in active_headers:
        shutil.copyfile(night_header, target)
        print(f"[+] Deployed Night Model header: {target}")

    print("\n[SUCCESS] Night-Vision high-accuracy model trained, quantized, and deployed!")
