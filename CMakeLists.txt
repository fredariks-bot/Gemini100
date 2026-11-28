cmake_minimum_required(VERSION 3.15)

project(TLA100A VERSION 1.1.0)



include(FetchContent)

FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 7.0.9)

FetchContent_MakeAvailable(JUCE)



juce_add_plugin(TLA100A

    COMPANY_NAME "SummitAudioClone"

    IS_SYNTH FALSE

    NEEDS_MIDI_INPUT FALSE

    NEEDS_MIDI_OUTPUT FALSE

    PLUGIN_MANUFACTURER_CODE SmAu

    PLUGIN_CODE Tla1

    FORMATS VST3

    PRODUCT_NAME "TLA-100A Leveling Amplifier")



target_sources(TLA100A PRIVATE TLA100A.cpp)

target_compile_definitions(TLA100A PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)

target_link_libraries(TLA100A PRIVATE juce::juce_audio_utils juce::juce_dsp PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
