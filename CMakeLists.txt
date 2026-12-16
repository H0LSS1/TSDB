# 要求使用至少 3.20 版本的 CMake。
cmake_minimum_required(VERSION 3.20)

# 声明项目名称为 tsdb，并启用 C++ 语言支持。
project(tsdb LANGUAGES CXX)

# 查找线程库，为 std::thread 和 std::shared_mutex 提供链接支持。
find_package(Threads REQUIRED)

# 要求所有目标使用 C++17 标准。
set(CMAKE_CXX_STANDARD 17)
# 当编译器不支持 C++17 时，让配置阶段直接失败。
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# 禁止编译器额外启用 GNU 等扩展，尽量保持代码符合标准 C++。
set(CMAKE_CXX_EXTENSIONS OFF)

# 创建一个仅用于传递编译选项的接口库。
# INTERFACE 库本身不生成二进制文件，只保存可复用的构建配置。
add_library(tsdb_compile_options INTERFACE)

# 为链接该接口库的目标启用编译警告。
target_compile_options(tsdb_compile_options
    # INTERFACE 表示这些选项会传递给使用该库的目标。
    INTERFACE
        # 启用常见的基础编译警告。
        -Wall
        # 启用额外的编译警告。
        -Wextra
        # 启用与 C++ 标准严格性相关的警告。
        -Wpedantic
)

# 启用 CTest 测试支持。
enable_testing()

# 创建一个名为 tsdb_record_smoke 的可执行测试程序。
add_executable(tsdb_record_smoke
    # 指定该测试程序的源文件。
    tests/record_smoke.cpp
)

# 为 tsdb_record_smoke 添加头文件搜索目录。
target_include_directories(tsdb_record_smoke
    # PRIVATE 表示该目录只供当前目标编译时使用。
    PRIVATE
        # PROJECT_SOURCE_DIR 是项目根目录的绝对路径。
        ${PROJECT_SOURCE_DIR}/include
)

# 将通用编译选项应用到测试程序。
target_link_libraries(tsdb_record_smoke
    # PRIVATE 表示编译选项不会继续传递给其他目标。
    PRIVATE
        tsdb_compile_options
)

# 向 CTest 注册一个名为 tsdb_record_smoke 的测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_record_smoke
    # 测试执行的目标程序。
    COMMAND tsdb_record_smoke
)

# 创建核心库，存放时序存储组件的核心实现。
add_library(tsdb_core STATIC
    src/codec.cpp
    src/device_file.cpp
    src/concurrent_device_file.cpp
    src/protocol.cpp
    src/tcp_server.cpp
    src/epoll_server.cpp
    src/thread_pool.cpp
)

# 设置核心库的头文件搜索路径。
target_include_directories(tsdb_core
    PUBLIC
        ${PROJECT_SOURCE_DIR}/include
)

# 为核心库启用通用编译选项。
target_link_libraries(tsdb_core
    PUBLIC
        tsdb_compile_options
        Threads::Threads
)

# 创建编解码测试程序。
add_executable(tsdb_codec_test
    tests/codec_test.cpp
)

# 将核心库链接到编解码测试程序。
target_link_libraries(tsdb_codec_test
    PRIVATE
        tsdb_core
)

# 将编解码测试注册到 CTest。
add_test(
    NAME tsdb_codec_test
    COMMAND tsdb_codec_test
)

# 创建设备文件追加测试程序。
add_executable(tsdb_device_file_test
    # 指定设备文件测试源文件。
    tests/device_file_test.cpp
)

# 将核心库链接到设备文件测试程序。
target_link_libraries(tsdb_device_file_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册设备文件测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_device_file_test
    # 测试执行的目标程序。
    COMMAND tsdb_device_file_test
)

# 创建时序存储命令行程序。
add_executable(tsdb_cli
    # 指定 CLI 源文件。
    tools/tsdb_cli.cpp
)

# 将核心存储库链接到 CLI。
target_link_libraries(tsdb_cli
    PRIVATE
        tsdb_core
)

# 创建并发读写测试程序。
add_executable(tsdb_concurrent_device_file_test
    # 指定并发测试源文件。
    tests/concurrent_device_file_test.cpp
)

# 将核心库链接到并发测试程序。
target_link_libraries(tsdb_concurrent_device_file_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册并发测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_concurrent_device_file_test
    # 测试执行的目标程序。
    COMMAND tsdb_concurrent_device_file_test
)

# 创建 TCP 协议编解码测试程序。
add_executable(tsdb_protocol_test
    # 指定协议测试源文件。
    tests/protocol_test.cpp
)

# 将核心库链接到协议测试程序。
target_link_libraries(tsdb_protocol_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册协议测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_protocol_test
    # 测试执行的目标程序。
    COMMAND tsdb_protocol_test
)

# 创建单连接 TCP 服务集成测试。
add_executable(tsdb_tcp_server_test
    # 指定 TCP 服务测试源文件。
    tests/tcp_server_test.cpp
)

# 将核心库链接到 TCP 服务测试程序。
target_link_libraries(tsdb_tcp_server_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册 TCP 服务集成测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_tcp_server_test
    # 测试执行的目标程序。
    COMMAND tsdb_tcp_server_test
)

# 创建 epoll 多连接集成测试。
add_executable(tsdb_epoll_server_test
    # 指定 epoll 测试源文件。
    tests/epoll_server_test.cpp
)

# 将核心库链接到 epoll 测试程序。
target_link_libraries(tsdb_epoll_server_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册 epoll 集成测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_epoll_server_test
    # 测试执行的目标程序。
    COMMAND tsdb_epoll_server_test
)

# 创建 epoll 并发压力测试程序。
add_executable(tsdb_epoll_stress_test
    # 指定压力测试源文件。
    tests/epoll_stress_test.cpp
)

# 将核心库链接到压力测试程序。
target_link_libraries(tsdb_epoll_stress_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册 epoll 压力测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_epoll_stress_test
    # 测试执行的目标程序。
    COMMAND tsdb_epoll_stress_test
)

# 创建 epoll 空闲连接超时测试程序。
add_executable(tsdb_epoll_timeout_test
    # 指定超时测试源文件。
    tests/epoll_timeout_test.cpp
)

# 将核心库链接到超时测试程序。
target_link_libraries(tsdb_epoll_timeout_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册 epoll 超时测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_epoll_timeout_test
    # 测试执行的目标程序。
    COMMAND tsdb_epoll_timeout_test
)

# 创建线程池单元测试程序。
add_executable(tsdb_thread_pool_test
    # 指定线程池测试源文件。
    tests/thread_pool_test.cpp
)

# 将核心库链接到线程池测试程序。
target_link_libraries(tsdb_thread_pool_test
    PRIVATE
        tsdb_core
)

# 向 CTest 注册线程池测试。
add_test(
    # 测试名称，运行 CTest 时会显示该名称。
    NAME tsdb_thread_pool_test
    # 测试执行的目标程序。
    COMMAND tsdb_thread_pool_test
)

# 创建单连接阻塞式 TCP 服务程序。
add_executable(tsdb_server
    # 指定服务入口源文件。
    tools/tsdb_server.cpp
)

# 将核心库链接到 TCP 服务程序。
target_link_libraries(tsdb_server
    PRIVATE
        tsdb_core
)

# 创建 epoll 多连接服务程序。
add_executable(tsdb_epoll_server
    # 指定 epoll 服务入口源文件。
    tools/tsdb_epoll_server.cpp
)

# 将核心库链接到 epoll 服务程序。
target_link_libraries(tsdb_epoll_server
    PRIVATE
        tsdb_core
)

# 创建按照简历口径运行的存储性能基准程序。
add_executable(tsdb_resume_benchmark
    # 指定性能基准源文件。
    tools/tsdb_resume_benchmark.cpp
)

# 将核心存储库链接到性能基准程序。
target_link_libraries(tsdb_resume_benchmark
    PRIVATE
        tsdb_core
)
