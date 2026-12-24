if(APPLE)
  enable_language(OBJCXX)
  set(GPU_SOURCES gpu/CpuFallbackMatcher.cpp gpu/MetalMatcher.mm)
else()
  set(GPU_SOURCES gpu/CpuFallbackMatcher.cpp)
endif()

add_library(matching_engine
  Exchange.cpp
  OrderBook.cpp
  Order.cpp
  TcpServer.cpp
  ${GPU_SOURCES}
)

if(APPLE)
  set_source_files_properties(gpu/MetalMatcher.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  target_link_libraries(matching_engine PUBLIC "-framework Metal" "-framework Foundation")
endif()

set_target_properties(matching_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(matching_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_library(fastlob SHARED c_api.cpp)
target_link_libraries(fastlob PRIVATE matching_engine)
target_include_directories(fastlob PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(OrderMatchingEngine main.cpp)
target_link_libraries(OrderMatchingEngine PRIVATE matching_engine)

add_executable(benchmark benchmark.cpp)
target_link_libraries(benchmark PRIVATE matching_engine)
