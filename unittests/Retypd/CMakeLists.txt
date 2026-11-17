enable_testing()

add_executable(
	ConstraintsGeneratorTest
	ConstraintsGeneratorTest.cpp
)
target_link_libraries(
	ConstraintsGeneratorTest
	GTest::gtest_main
	notdec-core
)

add_executable(
	TypeBuilderTest
	TypeBuilderTest.cpp
)
target_link_libraries(
	TypeBuilderTest
	GTest::gtest_main
	notdec-core
)

include(GoogleTest)
gtest_discover_tests(ConstraintsGeneratorTest)
gtest_discover_tests(TypeBuilderTest)
