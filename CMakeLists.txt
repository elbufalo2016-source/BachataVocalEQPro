cmake_minimum_required(VERSION 3.22)
project(BachataVocalEQPro VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(BVEQ
  PRODUCT_NAME "Bachata Vocal EQ Pro" COMPANY_NAME "Bachata Sound Studio"
  PLUGIN_MANUFACTURER_CODE Bsst PLUGIN_CODE Bveq
  FORMATS VST3 AU Standalone VST3_CATEGORIES Fx EQ COPY_PLUGIN_AFTER_BUILD FALSE)
juce_add_binary_data(Assets SOURCES Resources/splash.png)
target_sources(BVEQ PRIVATE Source/Plugin.cpp)
target_compile_definitions(BVEQ PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(BVEQ PRIVATE Assets juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)
