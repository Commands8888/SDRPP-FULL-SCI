cmake_minimum_required(VERSION 3.16...3.24)
project(sci_iq_notch_bank)

file(GLOB SRC "src/*.cpp")

include(\${SDRPP_MODULE_CMAKE})
target_include_directories(sci_iq_notch_bank PRIVATE "src/")