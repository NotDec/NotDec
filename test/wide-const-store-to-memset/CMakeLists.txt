enable_testing()

add_executable(
	WideConstStoreToMemsetTest
	WideConstStoreToMemsetPassTest.cpp
)
target_link_libraries(
	WideConstStoreToMemsetTest
	GTest::gtest_main
	notdec-typerecovery
)

include(GoogleTest)
gtest_discover_tests(WideConstStoreToMemsetTest)
