// ps2recomp: minimal stand-in for PCSX2's Config.h: only the DEV9 options used by the network
// code, filled from environment variables in iop_dev9.cpp (see ps2x::dev9::configure()).
#pragma once

#include "common/Pcsx2Defs.h"

#include <string>
#include <vector>

struct Pcsx2Config
{
    struct DEV9Options
    {
        enum struct NetApi : int
        {
            Unset = 0,
            PCAP_Bridged = 1,
            PCAP_Switched = 2,
            TAP = 3,
            Sockets = 4,
        };

        enum struct DnsMode : int
        {
            Manual = 0,
            Auto = 1,
            Internal = 2,
        };

        struct HostEntry
        {
            std::string Url;
            std::string Desc;
            u8 Address[4]{};
            bool Enabled = true;
        };

        bool EthEnable{false};
        NetApi EthApi{NetApi::Sockets};
        std::string EthDevice{"Auto"};
        bool EthLogDHCP{false};
        bool EthLogDNS{false};

        bool InterceptDHCP{true};
        u8 PS2IP[4]{};
        u8 Mask[4]{};
        u8 Gateway[4]{};
        u8 DNS1[4]{};
        u8 DNS2[4]{};
        bool AutoMask{true};
        bool AutoGateway{true};
        DnsMode ModeDNS1{DnsMode::Auto};
        DnsMode ModeDNS2{DnsMode::Auto};

        std::vector<HostEntry> EthHosts;

        bool HddEnable{false};
        std::string HddFile;
    };

    DEV9Options DEV9;
};

extern Pcsx2Config EmuConfig;
