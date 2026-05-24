@echo off
echo Compiling Alt-Drag Resizer...
g++ -O3 -std=c++17 main.cpp -o AltDragResizer.exe -luser32 -lshell32 -lgdi32 -ladvapi32 -mwindows -static-libgcc -static-libstdc++ -static
if %ERRORLEVEL% NEQ 0 (
    echo Compilation FAILED!
    exit /b %ERRORLEVEL%
)
echo Compilation successful! Generated AltDragResizer.exe
