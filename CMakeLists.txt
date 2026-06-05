cmake_minimum_required(VERSION 3.16)
project(VisionBarcodeGui VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Point these at the VisionBarcode dist package (defaults to the 1.2.0 package).
set(VB_DIST "E:/Projects/VisionBarcodeLib/dist/VisionBarcode-1.2.0-x64"
    CACHE PATH "Path to the VisionBarcode dist folder (with bin/lib/include)")

add_executable(VisionBarcodeGui WIN32
    main.cpp
    app.manifest
)

target_include_directories(VisionBarcodeGui PRIVATE "${VB_DIST}/include")
target_link_libraries(VisionBarcodeGui PRIVATE "${VB_DIST}/lib/VisionBarcodeC.lib")

if (MSVC)
    target_compile_options(VisionBarcodeGui PRIVATE /utf-8 /W3)
endif()

# Copy the runtime DLL next to the exe so it loads with no PATH changes.
add_custom_command(TARGET VisionBarcodeGui POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${VB_DIST}/bin/VisionBarcodeC.dll"
        "$<TARGET_FILE_DIR:VisionBarcodeGui>/VisionBarcodeC.dll")
