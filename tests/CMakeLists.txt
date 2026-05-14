find_package(GTest CONFIG REQUIRED)

add_executable(evolvejson_tests test_evolvejson.cpp)

target_compile_features(evolvejson_tests PRIVATE cxx_std_23)

target_link_libraries(evolvejson_tests PRIVATE
    evolvejson::evolvejson
    GTest::gtest
    GTest::gtest_main
)

if (MSVC)
    target_compile_options(evolvejson_tests PRIVATE
        /W4
        /permissive-
        /Zc:preprocessor
        /utf-8
    )
    target_compile_definitions(evolvejson_tests PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _UNICODE
        UNICODE
    )
endif()

include(GoogleTest)
gtest_discover_tests(evolvejson_tests
    DISCOVERY_MODE PRE_TEST
)
