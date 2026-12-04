cmake_minimum_required(VERSION 3.14)
project(netlib LANGUAGES CXX)

# netlib — header-only epoll + reactor network library
# C++17, zero dependencies beyond the STL

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(THREADS_PREFER_PTHREAD_FLAG TRUE)
find_package(Threads REQUIRED)

add_library(netlib INTERFACE)
add_library(netlib::netlib ALIAS netlib)
target_include_directories(netlib INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(netlib INTERFACE cxx_std_17)
target_link_libraries(netlib INTERFACE Threads::Threads)

# 安装公共头文件与可迁移的 CMake 包，供 find_package(netlib CONFIG) 使用。
set(netlib_install_cmakedir "${CMAKE_INSTALL_LIBDIR}/cmake/netlib")
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/netlibConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/netlibConfig.cmake"
    INSTALL_DESTINATION "${netlib_install_cmakedir}")

install(TARGETS netlib EXPORT netlibTargets)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/netlib"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    FILES_MATCHING PATTERN "*.h")
install(EXPORT netlibTargets
    FILE netlibTargets.cmake
    NAMESPACE netlib::
    DESTINATION "${netlib_install_cmakedir}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/netlibConfig.cmake"
    DESTINATION "${netlib_install_cmakedir}")

option(NETLIB_BUILD_EXAMPLES "Build example programs" OFF)
option(NETLIB_BUILD_TESTS "Build tests" OFF)

if(NETLIB_BUILD_TESTS)
    enable_testing()

    # 已有测试
    add_executable(test_net tests/test_net.cpp)
    target_link_libraries(test_net PRIVATE netlib)
    add_test(NAME test_net COMMAND test_net)

    foreach(buffer_target IN ITEMS test_buffer test_buffer_ndebug)
        add_executable(${buffer_target} tests/test_buffer.cpp tests/test_buffer_peer.cpp)
        target_link_libraries(${buffer_target} PRIVATE netlib)
        target_link_options(${buffer_target} PRIVATE "-Wl,--wrap=write")
        add_test(NAME ${buffer_target} COMMAND ${buffer_target})
        set_tests_properties(${buffer_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_buffer_ndebug PRIVATE NDEBUG)

    foreach(request_target IN ITEMS test_httprequest test_httprequest_ndebug)
        add_executable(${request_target} tests/http/test_httprequest.cpp tests/http/test_httprequest_peer.cpp)
        target_link_libraries(${request_target} PRIVATE netlib)
        add_test(NAME ${request_target} COMMAND ${request_target})
        set_tests_properties(${request_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_httprequest_ndebug PRIVATE NDEBUG)

    foreach(context_target IN ITEMS test_httpcontext test_httpcontext_ndebug)
        add_executable(${context_target} tests/http/test_httpcontext.cpp tests/http/test_httpcontext_peer.cpp)
        target_link_libraries(${context_target} PRIVATE netlib)
        add_test(NAME ${context_target} COMMAND ${context_target})
        set_tests_properties(${context_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_httpcontext_ndebug PRIVATE NDEBUG)

    foreach(response_target IN ITEMS test_httpresponse test_httpresponse_ndebug)
        add_executable(${response_target} tests/http/test_httpresponse.cpp tests/http/test_httpresponse_peer.cpp)
        target_link_libraries(${response_target} PRIVATE netlib)
        add_test(NAME ${response_target} COMMAND ${response_target})
        set_tests_properties(${response_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_httpresponse_ndebug PRIVATE NDEBUG)

    foreach(http_server_target IN ITEMS test_httpserver test_httpserver_ndebug)
        add_executable(${http_server_target} tests/http/test_httpserver.cpp tests/http/test_httpserver_peer.cpp)
        target_link_libraries(${http_server_target} PRIVATE netlib)
        add_test(NAME ${http_server_target} COMMAND ${http_server_target})
        set_tests_properties(${http_server_target} PROPERTIES TIMEOUT 25)
    endforeach()
    target_compile_definitions(test_httpserver_ndebug PRIVATE NDEBUG)

    foreach(http_demo_target IN ITEMS test_http_server_support test_http_server_support_ndebug)
        add_executable(${http_demo_target} tests/http/test_http_server_support.cpp)
        target_link_libraries(${http_demo_target} PRIVATE netlib)
        add_test(NAME ${http_demo_target} COMMAND ${http_demo_target})
        set_tests_properties(${http_demo_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_http_server_support_ndebug PRIVATE NDEBUG)

    foreach(connection_target IN ITEMS test_tcpconnection test_tcpconnection_ndebug)
        add_executable(${connection_target} tests/test_tcpconnection.cpp tests/test_tcpconnection_peer.cpp)
        target_link_libraries(${connection_target} PRIVATE netlib)
        target_link_options(${connection_target} PRIVATE
            "-Wl,--wrap=readv" "-Wl,--wrap=send" "-Wl,--wrap=shutdown")
        add_test(NAME ${connection_target} COMMAND ${connection_target})
        set_tests_properties(${connection_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_tcpconnection_ndebug PRIVATE NDEBUG)

    foreach(server_target IN ITEMS test_tcpserver test_tcpserver_ndebug)
        add_executable(${server_target} tests/test_tcpserver.cpp tests/test_tcpserver_peer.cpp)
        target_link_libraries(${server_target} PRIVATE netlib)
        target_link_options(${server_target} PRIVATE "-Wl,--wrap=socket" "-Wl,--wrap=accept4"
            "-Wl,--wrap=getsockname" "-Wl,--wrap=epoll_ctl" "-Wl,--wrap=close" "-Wl,--wrap=epoll_wait")
        add_test(NAME ${server_target} COMMAND ${server_target})
        set_tests_properties(${server_target} PROPERTIES TIMEOUT 25)
    endforeach()
    target_compile_definitions(test_tcpserver_ndebug PRIVATE NDEBUG)

    foreach(client_target IN ITEMS test_tcpclient test_tcpclient_ndebug)
        add_executable(${client_target} tests/test_tcpclient.cpp tests/test_tcpclient_peer.cpp)
        target_link_libraries(${client_target} PRIVATE netlib)
        target_link_options(${client_target} PRIVATE "-Wl,--wrap=connect" "-Wl,--wrap=send"
            "-Wl,--wrap=readv" "-Wl,--wrap=epoll_ctl")
        add_test(NAME ${client_target} COMMAND ${client_target})
        set_tests_properties(${client_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_tcpclient_ndebug PRIVATE NDEBUG)

    # 示例配置、真实 TCP 回声及正常停止的进程内验证。
    foreach(echo_target IN ITEMS test_echo_support test_echo_support_ndebug)
        add_executable(${echo_target} tests/test_echo_support.cpp)
        target_link_libraries(${echo_target} PRIVATE netlib)
        target_link_options(${echo_target} PRIVATE "-Wl,--wrap=accept4" "-Wl,--wrap=send"
            "-Wl,--wrap=readv" "-Wl,--wrap=signalfd" "-Wl,--wrap=epoll_ctl")
        add_test(NAME ${echo_target} COMMAND ${echo_target})
        set_tests_properties(${echo_target} PROPERTIES TIMEOUT 30)
    endforeach()
    target_compile_definitions(test_echo_support_ndebug PRIVATE NDEBUG)

    foreach(echo_client_target IN ITEMS test_echo_client_support test_echo_client_support_ndebug)
        add_executable(${echo_client_target} tests/test_echo_client_support.cpp)
        target_link_libraries(${echo_client_target} PRIVATE netlib)
        target_compile_options(${echo_client_target} PRIVATE -U_FORTIFY_SOURCE)
        target_link_options(${echo_client_target} PRIVATE "-Wl,--wrap=connect" "-Wl,--wrap=accept4"
            "-Wl,--wrap=read" "-Wl,--wrap=readv" "-Wl,--wrap=send" "-Wl,--wrap=write" "-Wl,--wrap=epoll_ctl")
        add_test(NAME ${echo_client_target} COMMAND ${echo_client_target})
        set_tests_properties(${echo_client_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_echo_client_support_ndebug PRIVATE NDEBUG)

    foreach(pingpong_target IN ITEMS test_pingpong_support test_pingpong_support_ndebug)
        add_executable(${pingpong_target} tests/test_pingpong_support.cpp)
        target_link_libraries(${pingpong_target} PRIVATE netlib)
        add_test(NAME ${pingpong_target} COMMAND ${pingpong_target})
        set_tests_properties(${pingpong_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_pingpong_support_ndebug PRIVATE NDEBUG)

    foreach(socket_target IN ITEMS test_socket test_socket_ndebug)
        add_executable(${socket_target} tests/test_socket.cpp tests/test_socket_peer.cpp)
        target_link_libraries(${socket_target} PRIVATE netlib)
        add_test(NAME ${socket_target} COMMAND ${socket_target})
        set_tests_properties(${socket_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_socket_ndebug PRIVATE NDEBUG)

    foreach(connector_target IN ITEMS test_connector test_connector_ndebug)
        add_executable(${connector_target} tests/test_connector.cpp tests/test_connector_peer.cpp)
        target_link_libraries(${connector_target} PRIVATE netlib)
        target_link_options(${connector_target} PRIVATE "-Wl,--wrap=socket" "-Wl,--wrap=connect"
            "-Wl,--wrap=getpeername" "-Wl,--wrap=epoll_wait")
        add_test(NAME ${connector_target} COMMAND ${connector_target})
        set_tests_properties(${connector_target} PROPERTIES TIMEOUT 20)
    endforeach()
    target_compile_definitions(test_connector_ndebug PRIVATE NDEBUG)

    foreach(acceptor_target IN ITEMS test_acceptor test_acceptor_ndebug)
        add_executable(${acceptor_target} tests/test_acceptor.cpp tests/test_acceptor_peer.cpp)
        target_link_libraries(${acceptor_target} PRIVATE netlib)
        target_link_options(${acceptor_target} PRIVATE
            "-Wl,--wrap=socket" "-Wl,--wrap=accept4" "-Wl,--wrap=epoll_ctl" "-Wl,--wrap=open")
        add_test(NAME ${acceptor_target} COMMAND ${acceptor_target})
        set_tests_properties(${acceptor_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_acceptor_ndebug PRIVATE NDEBUG)

    add_executable(test_channel tests/test_channel.cpp tests/test_channel_peer.cpp)
    target_link_libraries(test_channel PRIVATE netlib)
    add_test(NAME test_channel COMMAND test_channel)

    add_executable(test_channel_ndebug tests/test_channel.cpp tests/test_channel_peer.cpp)
    target_link_libraries(test_channel_ndebug PRIVATE netlib)
    target_compile_definitions(test_channel_ndebug PRIVATE NDEBUG)
    add_test(NAME test_channel_ndebug COMMAND test_channel_ndebug)
    set_tests_properties(test_channel test_channel_ndebug PROPERTIES TIMEOUT 30)

    # EPollPoller 使用真实后端，只对 epoll_wait 的异常路径进行一次性故障注入。
    foreach(poller_target IN ITEMS test_epollpoller test_epollpoller_ndebug)
        add_executable(${poller_target} tests/test_epollpoller.cpp)
        target_link_libraries(${poller_target} PRIVATE netlib)
        target_link_options(${poller_target} PRIVATE "-Wl,--wrap=epoll_wait")
        add_test(NAME ${poller_target} COMMAND ${poller_target})
        set_tests_properties(${poller_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_epollpoller_ndebug PRIVATE NDEBUG)

    # EventLoop 独立测试使用 tests/support 的 poll(2) 后端进行故障注入。
    foreach(eventloop_target IN ITEMS test_eventloop test_eventloop_ndebug)
        add_executable(${eventloop_target} tests/test_eventloop.cpp tests/test_eventloop_peer.cpp)
        target_include_directories(${eventloop_target} BEFORE PRIVATE tests/support)
        target_link_libraries(${eventloop_target} PRIVATE netlib)
        add_test(NAME ${eventloop_target} COMMAND ${eventloop_target})
        set_tests_properties(${eventloop_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_eventloop_ndebug PRIVATE NDEBUG)

    foreach(loopthread_target IN ITEMS test_eventloopthread test_eventloopthread_ndebug)
        add_executable(${loopthread_target} tests/test_eventloopthread.cpp tests/test_eventloopthread_peer.cpp)
        target_link_libraries(${loopthread_target} PRIVATE netlib)
        add_test(NAME ${loopthread_target} COMMAND ${loopthread_target})
        set_tests_properties(${loopthread_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_eventloopthread_ndebug PRIVATE NDEBUG)

    foreach(loopthreadpool_target IN ITEMS test_eventloopthreadpool test_eventloopthreadpool_ndebug)
        add_executable(${loopthreadpool_target} tests/test_eventloopthreadpool.cpp tests/test_eventloopthreadpool_peer.cpp)
        target_link_libraries(${loopthreadpool_target} PRIVATE netlib)
        add_test(NAME ${loopthreadpool_target} COMMAND ${loopthreadpool_target})
        set_tests_properties(${loopthreadpool_target} PROPERTIES TIMEOUT 15)
    endforeach()
    target_compile_definitions(test_eventloopthreadpool_ndebug PRIVATE NDEBUG)

    add_executable(test_ucontext tests/test_ucontext.cpp)
    target_link_libraries(test_ucontext PRIVATE netlib)
    add_test(NAME test_ucontext COMMAND test_ucontext)

    add_executable(test_semaphore tests/test_semaphore.cpp)
    target_link_libraries(test_semaphore PRIVATE netlib)
    add_test(NAME test_semaphore COMMAND test_semaphore)

    # 阶段一：协程核心（按依赖顺序添加）
    add_executable(test_log tests/test_log.cpp)
    target_link_libraries(test_log PRIVATE netlib)
    add_test(NAME test_log COMMAND test_log)

    # 同一套日志测试在禁用标准 assert 时仍须验证 FATAL 和项目断言
    add_executable(test_log_ndebug tests/test_log.cpp)
    target_link_libraries(test_log_ndebug PRIVATE netlib)
    target_compile_definitions(test_log_ndebug PRIVATE NDEBUG)
    add_test(NAME test_log_ndebug COMMAND test_log_ndebug)
    set_tests_properties(test_log test_log_ndebug PROPERTIES TIMEOUT 30)

    add_executable(test_thread tests/test_thread.cpp)
    target_link_libraries(test_thread PRIVATE netlib)
    add_test(NAME test_thread COMMAND test_thread)

    add_executable(test_fiber tests/test_fiber.cpp)
    target_link_libraries(test_fiber PRIVATE netlib)
    add_test(NAME test_fiber COMMAND test_fiber)

    add_executable(test_scheduler tests/test_scheduler.cpp)
    target_link_libraries(test_scheduler PRIVATE netlib)
    add_test(NAME test_scheduler COMMAND test_scheduler)

    # muduo 路线的 Timer 重启语义与 Timestamp 单位换算，含多翻译单元和 NDEBUG。
    foreach(timer_target IN ITEMS test_timer test_timer_ndebug)
        add_executable(${timer_target} tests/test_timer.cpp tests/test_timer_peer.cpp)
        target_link_libraries(${timer_target} PRIVATE netlib)
        add_test(NAME ${timer_target} COMMAND ${timer_target})
        set_tests_properties(${timer_target} PROPERTIES TIMEOUT 10)
    endforeach()
    target_compile_definitions(test_timer_ndebug PRIVATE NDEBUG)

    foreach(timer_queue_target IN ITEMS test_timerqueue test_timerqueue_ndebug)
        add_executable(${timer_queue_target} tests/test_timerqueue.cpp)
        target_link_libraries(${timer_queue_target} PRIVATE netlib)
        # 使优化构建也经由 read 符号，让故障注入覆盖 timerfd 读取。
        target_compile_options(${timer_queue_target} PRIVATE -U_FORTIFY_SOURCE)
        target_link_options(${timer_queue_target} PRIVATE "-Wl,--wrap=timerfd_create"
            "-Wl,--wrap=epoll_ctl" "-Wl,--wrap=read" "-Wl,--wrap=gettimeofday")
        add_test(NAME ${timer_queue_target} COMMAND ${timer_queue_target})
        set_tests_properties(${timer_queue_target} PROPERTIES TIMEOUT 10)
    endforeach()
    target_compile_definitions(test_timerqueue_ndebug PRIVATE NDEBUG)
endif()

if(NETLIB_BUILD_EXAMPLES)
    add_executable(echo_server examples/echo_server.cpp)
    target_link_libraries(echo_server PRIVATE netlib)

    add_executable(http_server examples/http_server.cpp)
    target_link_libraries(http_server PRIVATE netlib)

    add_executable(echo_client examples/echo_client.cpp)
    target_link_libraries(echo_client PRIVATE netlib)

    add_executable(pingpong_client examples/pingpong_client.cpp)
    target_link_libraries(pingpong_client PRIVATE netlib)

    if(NETLIB_BUILD_TESTS)
        add_executable(test_echo_process tests/test_echo_process.cpp)
        target_link_libraries(test_echo_process PRIVATE netlib)
        add_dependencies(test_echo_process echo_server)
        add_test(NAME test_echo_process COMMAND test_echo_process $<TARGET_FILE:echo_server>)
        set_tests_properties(test_echo_process PROPERTIES TIMEOUT 30)

        add_executable(test_http_server_process tests/http/test_http_server_process.cpp)
        target_link_libraries(test_http_server_process PRIVATE netlib)
        add_dependencies(test_http_server_process http_server)
        add_test(NAME test_http_server_process COMMAND test_http_server_process $<TARGET_FILE:http_server>)
        set_tests_properties(test_http_server_process PROPERTIES TIMEOUT 25)

        add_executable(test_echo_client_process tests/test_echo_client_process.cpp)
        target_link_libraries(test_echo_client_process PRIVATE netlib)
        add_dependencies(test_echo_client_process echo_server echo_client)
        add_test(NAME test_echo_client_process
            COMMAND test_echo_client_process $<TARGET_FILE:echo_server> $<TARGET_FILE:echo_client>)
        set_tests_properties(test_echo_client_process PROPERTIES TIMEOUT 20)

        add_executable(test_pingpong_process tests/test_pingpong_process.cpp)
        target_link_libraries(test_pingpong_process PRIVATE netlib)
        add_dependencies(test_pingpong_process echo_server pingpong_client)
        add_test(NAME test_pingpong_process
            COMMAND test_pingpong_process $<TARGET_FILE:echo_server> $<TARGET_FILE:pingpong_client>)
        set_tests_properties(test_pingpong_process PROPERTIES TIMEOUT 20)
    endif()
endif()
