cmake_minimum_required(VERSION 3.21)

project(ps2xIOP LANGUAGES CXX)

option(PS2X_IOP_BUILD_TESTS "Build ps2xIOP emulator smoke tests" OFF)

add_library(ps2_iop STATIC
    src/ps2_path.cpp
    src/iop_module_manager.cpp
    src/iop_subsystem.cpp
    src/emulator/iop_emulator.cpp
    src/emulator/core/iop_cpu.cpp
    src/emulator/core/iop_kernel.cpp
    src/emulator/core/iop_memory.cpp
    src/emulator/core/iop_spu2.cpp
    src/emulator/services/iop_module_loader.cpp
    src/emulator/services/iop_rpc.cpp
    src/emulator/imports/iop_cdvd.cpp
    src/emulator/imports/iop_heaplib.cpp
    src/emulator/imports/iop_imports.cpp
    src/emulator/imports/iop_intrman.cpp
    src/emulator/imports/iop_ioman.cpp
    src/emulator/imports/iop_loadcore.cpp
    src/emulator/imports/iop_stdio.cpp
    src/emulator/imports/iop_sysclib.cpp
    src/emulator/imports/iop_sysmem.cpp
    src/emulator/imports/iop_timrman.cpp
    src/emulator/imports/iop_vblank.cpp
    src/modules/dbcman.cpp
    src/modules/libsd.cpp
    src/modules/mcserv.cpp
    src/emulator/core/iop_dev9.cpp
)

# DEV9 network adapter: PCSX2's SMAP + sockets NAT + internal DHCP/DNS (GPL-3.0+), built
# against small stand-ins for PCSX2's common headers (src/emulator/dev9/shim).
set(PS2X_DEV9_SOURCES
    src/emulator/dev9/DEV9/AdapterUtils.cpp
    src/emulator/dev9/DEV9/DEV9.cpp
    src/emulator/dev9/DEV9/net.cpp
    src/emulator/dev9/DEV9/smap.cpp
    src/emulator/dev9/DEV9/sockets.cpp
    src/emulator/dev9/DEV9/InternalServers/DHCP_Logger.cpp
    src/emulator/dev9/DEV9/InternalServers/DHCP_Server.cpp
    src/emulator/dev9/DEV9/InternalServers/DNS_Logger.cpp
    src/emulator/dev9/DEV9/InternalServers/DNS_Server.cpp
    src/emulator/dev9/DEV9/PacketReader/EthernetFrame.cpp
    src/emulator/dev9/DEV9/PacketReader/EthernetFrameEditor.cpp
    src/emulator/dev9/DEV9/PacketReader/ARP/ARP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/ARP/ARP_PacketEditor.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/IP_Options.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/IP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/ICMP/ICMP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/TCP/TCP_Options.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/TCP/TCP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/UDP/UDP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/UDP/DHCP/DHCP_Options.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/UDP/DHCP/DHCP_Packet.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/UDP/DNS/DNS_Classes.cpp
    src/emulator/dev9/DEV9/PacketReader/IP/UDP/DNS/DNS_Packet.cpp
    src/emulator/dev9/DEV9/Sessions/BaseSession.cpp
    src/emulator/dev9/DEV9/Sessions/ICMP_Session/ICMP_Session.cpp
    src/emulator/dev9/DEV9/Sessions/TCP_Session/TCP_Session.cpp
    src/emulator/dev9/DEV9/Sessions/TCP_Session/TCP_Session_In.cpp
    src/emulator/dev9/DEV9/Sessions/TCP_Session/TCP_Session_Out.cpp
    src/emulator/dev9/DEV9/Sessions/UDP_Session/UDP_Common.cpp
    src/emulator/dev9/DEV9/Sessions/UDP_Session/UDP_FixedPort.cpp
    src/emulator/dev9/DEV9/Sessions/UDP_Session/UDP_Session.cpp
    src/emulator/dev9/DEV9/Sessions/UDP_Session/UDP_Relay.cpp
)
target_sources(ps2_iop PRIVATE ${PS2X_DEV9_SOURCES})

# SPU2 (sound processor): PCSX2's SPU2 (GPL-3.0+), behind core/iop_spu2.cpp. Built with small
# stand-ins for the PCSX2 headers it includes (src/emulator/spu2/shim, plus the DEV9 shim's types).
set(PS2X_SPU2_SOURCES
    src/emulator/spu2/SPU2/ADSR.cpp
    src/emulator/spu2/SPU2/Dma.cpp
    src/emulator/spu2/SPU2/Mixer.cpp
    src/emulator/spu2/SPU2/ReadInput.cpp
    src/emulator/spu2/SPU2/RegTable.cpp
    src/emulator/spu2/SPU2/Reverb.cpp
    src/emulator/spu2/SPU2/ReverbResample.cpp
    src/emulator/spu2/SPU2/spu2_glue.cpp
    src/emulator/spu2/SPU2/spu2sys.cpp
)
target_sources(ps2_iop PRIVATE ${PS2X_SPU2_SOURCES})
set_source_files_properties(${PS2X_SPU2_SOURCES} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/spu2;${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/spu2/shim")
if(MSVC)
    set_property(SOURCE ${PS2X_SPU2_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
        "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/spu2/shim/spu2_prefix.h;/W0")
else()
    set_property(SOURCE ${PS2X_SPU2_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
        "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/spu2/shim/spu2_prefix.h;-w")
endif()
if(EMSCRIPTEN)
    # Browser: DEV9's sockets go over a WebSocket to the page's relay (no sockets in a browser).
    target_sources(ps2_iop PRIVATE src/emulator/dev9/web_sockets.cpp)
endif()
if(MSVC)
    set_source_files_properties(${PS2X_DEV9_SOURCES} src/emulator/core/iop_dev9.cpp
        PROPERTIES COMPILE_OPTIONS "/W0;/wd4996;/utf-8")
    # PCSX2 is built with UNICODE (GetAddrInfoExW etc.).
    set_source_files_properties(${PS2X_DEV9_SOURCES} PROPERTIES COMPILE_DEFINITIONS "UNICODE;_UNICODE")
endif()
if(WIN32)
    target_compile_definitions(ps2_iop PRIVATE _WINSOCK_DEPRECATED_NO_WARNINGS _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(ps2_iop PUBLIC ws2_32 iphlpapi)
else()
    # The DEV9 sources come from PCSX2, which selects its POSIX socket paths with __POSIX__.
    target_compile_definitions(ps2_iop PRIVATE __POSIX__)
endif()

target_compile_features(ps2_iop PUBLIC cxx_std_20)

if(EMSCRIPTEN)
    # Same ThinLTO as the runtime, so the IOP interpreter and the SPU2 mixer inline across files.
    target_compile_options(ps2_iop PRIVATE -flto=thin)
endif()

target_include_directories(ps2_iop
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/dev9
        ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/dev9/shim
)

add_library(ps2x::iop ALIAS ps2_iop)

if(PS2X_IOP_BUILD_TESTS)
    enable_testing()
    add_executable(ps2_iop_emulator_tests tests/iop_emulator_tests.cpp)
    target_link_libraries(ps2_iop_emulator_tests PRIVATE ps2_iop)
    add_test(NAME ps2_iop_emulator_tests COMMAND ps2_iop_emulator_tests)

    add_executable(ps2_iop_import_tests tests/iop_import_tests.cpp)
    target_link_libraries(ps2_iop_import_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_import_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_import_tests COMMAND ps2_iop_import_tests)

    add_executable(ps2_iop_compatibility_tests tests/iop_compatibility_tests.cpp)
    target_link_libraries(ps2_iop_compatibility_tests PRIVATE ps2_iop)
    add_test(NAME ps2_iop_compatibility_tests COMMAND ps2_iop_compatibility_tests)

    add_executable(ps2_iop_import_version_tests tests/iop_import_version_tests.cpp)
    target_link_libraries(ps2_iop_import_version_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_import_version_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_import_version_tests COMMAND ps2_iop_import_version_tests)

endif()

install(TARGETS ps2_iop
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/
    DESTINATION include
)
