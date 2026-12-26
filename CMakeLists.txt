cmake_minimum_required(VERSION 3.20)
project(fastdl VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(fastdl
    src/main.cpp
    src/utils.cpp
    src/config.cpp
    src/progress.cpp
    src/netif.cpp
    src/conns.cpp
    src/http_client.cpp
    src/ftp.cpp
    src/direct.cpp
    src/cli.cpp
)

target_include_directories(fastdl PRIVATE src)

target_compile_definitions(fastdl PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    SECURITY_WIN32
    FASTDL_VERSION="${PROJECT_VERSION}"
)

if(MINGW)
    target_compile_options(fastdl PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
    target_link_options(fastdl PRIVATE -static -static-libgcc -static-libstdc++ -s)
elseif(MSVC)
    target_compile_options(fastdl PRIVATE /O2 /W3 /utf-8 /EHsc)
endif()

target_link_libraries(fastdl PRIVATE
    ws2_32
    iphlpapi
    secur32
    crypt32
    bcrypt
)
