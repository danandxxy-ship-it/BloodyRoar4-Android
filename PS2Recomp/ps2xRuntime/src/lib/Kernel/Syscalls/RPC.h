#pragma once

#include "ps2_syscalls.h"
#include "ps2x/iop/iop_host.h"

#include <functional>

namespace ps2_syscalls
{
    // IOP -> EE RPC: a server the EE registered with sceSifRegisterRpc (an IRX binds and calls it).
    bool findEeRpcServer(uint8_t *rdram, uint32_t sid, ps2x::iop::EeRpcServerInfo &info);
    // Copies the send data into the server buffer and queues func(fno, buffer, sendSize) on the EE;
    // onComplete receives its result pointer (v0) once it has returned.
    bool callEeRpcServer(uint8_t *rdram,
                         PS2Runtime *runtime,
                         uint32_t sid,
                         uint32_t function,
                         const void *sendData,
                         size_t sendSize,
                         std::function<void(uint32_t)> onComplete);

    void SifStopModule(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifLoadModule(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifSearchModuleByName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifInitRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifBindRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifCallRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifRegisterRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifCheckStatRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifSetRpcQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifRemoveRpcQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void SifRemoveRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceSifCallRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceSifSendCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceRpcGetPacket(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
