# C++23 与工具链策略

CMake 必须设置 CMAKE_CXX_STANDARD=23、CMAKE_CXX_STANDARD_REQUIRED=ON、CMAKE_CXX_EXTENSIONS=OFF，并通过 cxx_std_23 传播语言需求。不得静默衰减到 C++20。

首批实际依赖：
- std::expected：错误/结果。
- std::move_only_function：支持移动独占捕获的任务。
- std::jthread、std::stop_token、stop-token condition variable wait。
- std::span：借用字节视图。

语言模式和标准库特性是两个维度；CI 记录 GCC、Clang、MSVC 版本，不能只凭编译器版本号推断所有 C++23 库特性已支持。

参考：
- CMake: https://cmake.org/cmake/help/latest/prop_tgt/CXX_STANDARD.html
- GCC: https://gcc.gnu.org/onlinedocs/libstdc++/manual/status.html
- Clang: https://clang.llvm.org/cxx_status.html
- MSVC: https://learn.microsoft.com/en-us/cpp/overview/what-s-new-for-msvc

支持矩阵仅以当前 HEAD 实际 CI 结果为准。
