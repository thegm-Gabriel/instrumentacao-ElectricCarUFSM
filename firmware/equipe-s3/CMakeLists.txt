cmake_minimum_required(VERSION 3.16.0)
set(IDF_TARGET "esp32c3" CACHE STRING "Alvo do satélite da Equipe")
if(NOT IDF_TARGET STREQUAL "esp32c3")
    message(FATAL_ERROR "O satélite da Equipe requer ESP32-C3 SuperMini Plus.")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
if(DEFINED ENV{VERSAO_FIRMWARE})
    set(PROJECT_VER "$ENV{VERSAO_FIRMWARE}")
else()
    set(PROJECT_VER "0.1.0")
endif()
project(esp32c3_equipe)
# Impede que uma instalação incompleta use bibliotecas de outro processador.
foreach(arquivo IN ITEMS libc.a libm.a)
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -march=rv32imc_zicsr_zifencei -mabi=ilp32
                -fno-rtti "-print-file-name=${arquivo}"
        OUTPUT_VARIABLE biblioteca
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    set(tamanho 0)
    if(EXISTS "${biblioteca}" AND biblioteca MATCHES "rv32imc_zicsr_zifencei/ilp32/")
        file(SIZE "${biblioteca}" tamanho)
    endif()
    if(tamanho EQUAL 0)
        message(FATAL_ERROR "Biblioteca ${arquivo} do ESP32-C3 ausente ou vazia. Reinstale o toolchain RISC-V do projeto.")
    endif()
endforeach()
