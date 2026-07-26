cmake_minimum_required(VERSION 3.10)
project(RK3568Monitor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

# Qt5
find_package(Qt5 REQUIRED COMPONENTS Widgets)

add_executable(rk3568_monitor
    main.cpp
    monitor_metrics.cpp
    monitor_window.cpp
)

target_link_libraries(rk3568_monitor Qt5::Widgets)

# 编译选项
target_compile_options(rk3568_monitor PRIVATE -Wall)

include(GNUInstallDirs)
install(TARGETS rk3568_monitor RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
