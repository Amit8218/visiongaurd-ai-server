@echo off
title ESP32-S3 Night-Vision Test Launcher
cd /d "%~dp0"
echo =================================================================
echo   🌙  ESP32-S3 NIGHT-VISION TEST LAUNCHER (NoIR / IR Mode)
echo   Targets: HUMAN, DOG, TIGER, BEAR
echo =================================================================
echo.

if not "%~1"=="" (
    echo [i] Processing provided video: "%~1"
    set /p esp_ip="Enter ESP32 IP to process frames [default: 192.168.31.127]: "
    if "%esp_ip%"=="" set esp_ip=192.168.31.127
    python night_viewer.py --source video --video "%~1" --esp-ip %esp_ip%
    goto end
)

echo Choose Input Source:
echo   [1] ESP32 Camera (Live Wi-Fi Stream from ESP32)
echo   [2] PC Web Camera (Captures Webcam -^> NoIR Filter -^> Processes ON ESP32)
echo   [3] Upload / Test Local Video (.mp4 -^> NoIR Filter -^> Processes ON ESP32)
echo.
set /p opt="Enter choice [1, 2, or 3, default=2]: "

if "%opt%"=="1" (
    set /p esp_ip="Enter ESP32 IP [default: 192.168.31.127]: "
    if "%esp_ip%"=="" set esp_ip=192.168.31.127
    python night_viewer.py --source esp --esp-ip %esp_ip%
) else if "%opt%"=="3" (
    echo.
    echo Tip: You can drag and drop your video file directly onto this window!
    set /p vfile="Enter video path or press ENTER: "
    set /p esp_ip="Enter ESP32 IP [default: 192.168.31.127]: "
    if "%esp_ip%"=="" set esp_ip=192.168.31.127
    if "%vfile%"=="" (
        python night_viewer.py --source video --esp-ip %esp_ip%
    ) else (
        python night_viewer.py --source video --video %vfile% --esp-ip %esp_ip%
    )
) else (
    set /p esp_ip="Enter ESP32 IP to process frames [default: 192.168.31.127]: "
    if "%esp_ip%"=="" set esp_ip=192.168.31.127
    python night_viewer.py --source webcam --webcam 0 --esp-ip %esp_ip%
)

:end
echo.
pause
