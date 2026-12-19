@echo off
title ESP32-S3 Vision Guard Launcher
cd /d "%~dp0"
echo =================================================================
echo   🚀 ESP32-S3 MULTI-TARGET VISION GUARD
echo   Detects: HUMAN, DOG, TIGER, BEAR
echo =================================================================
echo.
echo Choose which vision pipeline to launch:
echo   [1] ☀️ Day Vision (RGB Color, Daylight - Webcam / Video / ESP-Cam)
echo   [2] 🌙 Night Vision (NoIR / IR Infrared - Webcam / Video / ESP-Cam)
echo.
set /p mode="Enter choice [1 or 2, default=1]: "

if "%mode%"=="2" (
    call "night_vision\run_night_test.bat" %*
) else (
    call "day_vision\run_day_test.bat" %*
)
