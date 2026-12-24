add_library(DsBridge STATIC Bridge.cpp ${CMAKE_SOURCE_DIR}/Source/Common/HostFeatures.cpp ${CMAKE_SOURCE_DIR}/Source/Common/CPUInfo.cpp ${CMAKE_SOURCE_DIR}/Source/Common/Linux/LinuxVersion.cpp)
target_include_directories(DsBridge PRIVATE ${CMAKE_BINARY_DIR}/generated ${CMAKE_SOURCE_DIR}/Source ${CMAKE_SOURCE_DIR}/External/range-v3/include)
target_link_libraries(DsBridge PRIVATE FEXCore FEXCore_Base JemallocDummy FEXHeaderUtils fmt::fmt)
