// Node.js platform for the WebAssembly build (headless test with the null GS sink): real files
// through NODERAWFS, nothing to set up, and no in-page GS host.

#include <cstdint>

namespace ps2live
{
	struct RingHeader;
}

void ps2xWasmPlatformInit(int&, char**&)
{
}

bool ps2xWebStartGsHost(ps2live::RingHeader*)
{
	return false;
}

bool ps2xHostAudioInit()
{
	return false;
}

bool ps2xHostAudioWantsFrames(int)
{
	return false;
}

void ps2xHostAudioWrite(const int16_t*, int)
{
}
