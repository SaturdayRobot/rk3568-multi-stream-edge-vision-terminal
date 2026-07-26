# CMake Toolchain file for RK3568 (ARM64)
# 使用方法: cmake .. -DCMAKE_TOOLCHAIN_FILE=../toolchain.cmake

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# 交叉编译器路径
set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

# Qt5交叉编译SYSROOT（关键配置）
# 根据你的Qt5安装路径修改
set(QT5_SYSROOT "/usr/aarch64-linux-gnu" CACHE PATH "Qt5 sysroot for cross-compilation")
set(CMAKE_FIND_ROOT_PATH "/usr/aarch64-linux-gnu" "${QT5_SYSROOT}")

# 搜索模式
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Qt5交叉编译的关键配置
set(Qt5_DIR "${QT5_SYSROOT}/lib/cmake/Qt5" CACHE PATH "Qt5 cmake dir")
