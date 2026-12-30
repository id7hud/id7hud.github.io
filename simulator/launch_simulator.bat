@echo off
title BMW G38 ID7 HUD Simulator
cd /d "%~dp0"
start "" "http://127.0.0.1:3870"
node server.js
pause
