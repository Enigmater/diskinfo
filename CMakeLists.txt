cmake_minimum_required(VERSION 3.16)
project(diskinfo VERSION 2.0 LANGUAGES CXX)
# Одна программа: платформенное чтение, разметка, файловые системы и CLI.
add_executable(diskinfo src/main.cpp src/disk.cpp src/partitions.cpp src/filesystems.cpp src/platform.cpp src/hash.cpp src/backup.cpp)
target_compile_features(diskinfo PRIVATE cxx_std_17)
if(MSVC)
  # /utf-8 сохраняет русские комментарии и исходники независимо от кодовой страницы ОС.
  target_compile_options(diskinfo PRIVATE /W4 /utf-8)
else()
  target_compile_options(diskinfo PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
endif()
if(WIN32)
  target_compile_definitions(diskinfo PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MINGW)
    # На Windows аргументы принимает Unicode-точка входа wmain.
    target_link_options(diskinfo PRIVATE -municode)
  endif()
else()
  # Для 32-битных Linux-сборок off_t должен вмещать смещения больше 2 ГиБ.
  target_compile_definitions(diskinfo PRIVATE _FILE_OFFSET_BITS=64)
endif()
include(CTest)
if(BUILD_TESTING)
  # Python нужен для интеграционных тестов, но не для работы самой программы.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME image_tests COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_images.py $<TARGET_FILE:diskinfo>)
    add_test(NAME extension_tests COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_extensions.py $<TARGET_FILE:diskinfo>)
  endif()
endif()
