cmake_minimum_required(VERSION 3.28)

project(deribit_engine LANGUAGES CXX)

add_library(deribit_engine STATIC
    src/json_rpc.cpp
    src/ws_transport.cpp
    src/market.cpp
    src/strategy.cpp
    src/rate_limiter.cpp
    src/order_reconciler.cpp
    src/engine.cpp
)

target_compile_options(deribit_engine PUBLIC
    $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-std=c++2c>
)

target_include_directories(deribit_engine
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

find_package(Boost REQUIRED COMPONENTS system)
find_package(OpenSSL REQUIRED)
find_package(nlohmann_json CONFIG QUIET)

target_link_libraries(deribit_engine
    PUBLIC
        Boost::system
        OpenSSL::SSL
        OpenSSL::Crypto
)

if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(deribit_engine PUBLIC nlohmann_json::nlohmann_json)
endif()

target_compile_definitions(deribit_engine PUBLIC BOOST_ASIO_NO_DEPRECATED)
 
add_executable(deribit_engine_app src/main.cpp)
target_link_libraries(deribit_engine_app PRIVATE deribit_engine)
 
add_executable(market_strategy_tests tests/market_strategy_tests.cpp)
target_link_libraries(market_strategy_tests PRIVATE deribit_engine)

add_executable(json_rpc_tests tests/json_rpc_tests.cpp)
target_link_libraries(json_rpc_tests PRIVATE deribit_engine)
 
add_executable(limiter_reconciler_tests tests/limiter_reconciler_tests.cpp)
target_link_libraries(limiter_reconciler_tests PRIVATE deribit_engine)
 
add_executable(dynamic_limits_tests tests/dynamic_limits_tests.cpp)
target_link_libraries(dynamic_limits_tests PRIVATE deribit_engine)

add_executable(order_acceptance_tests tests/order_acceptance_tests.cpp)
target_link_libraries(order_acceptance_tests PRIVATE deribit_engine)
 
add_executable(expiry_timestamp_tests tests/expiry_timestamp_tests.cpp)
target_link_libraries(expiry_timestamp_tests PRIVATE deribit_engine)
 
add_executable(asset_selection_tests tests/asset_selection_tests.cpp)
target_link_libraries(asset_selection_tests PRIVATE deribit_engine)
 
add_executable(multi_future_tests tests/multi_future_tests.cpp)
target_link_libraries(multi_future_tests PRIVATE deribit_engine)
 
add_executable(strategy_safety_tests tests/strategy_safety_tests.cpp)
target_link_libraries(strategy_safety_tests PRIVATE deribit_engine)
 
add_executable(engine_safety_tests tests/engine_safety_tests.cpp)
target_link_libraries(engine_safety_tests PRIVATE deribit_engine)
 
add_executable(strategy_engine_integration_tests tests/strategy_engine_integration_tests.cpp)
target_link_libraries(strategy_engine_integration_tests PRIVATE deribit_engine)
