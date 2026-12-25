// GS host for the browser build: the consumer side of the live ring (gs_dump_writer.cpp) running
// on the page's main thread, drawing with the GS, VIF1/VU1 and GIF of the Play! emulator
// (https://github.com/jpd002/Play-, BSD-2-Clause): GSH_OpenGL on WebGL2, VU1 on Play!'s
// WebAssembly JIT.
//
// It does what pcsx2-gsrunner -live does with the same stream (GSDumpReplayer.cpp):
//   header + privileged GS registers, then packets
//   Transfer(path, data) -> GIF path 1/2/3      VSync(field) -> vblank, flip
//   Registers(8 KB)      -> privileged regs     ReadFIFO2    -> local->host transfer
//   0x10 VIF1 stream     -> VIF1 (UNPACK/MPG fill VU1, MSCAL runs it, XGKICK/DIRECT reach the GIF)
//   0x11 VIF1 register   -> FBRST / ERR / MARK
// It runs once per browser frame (requestAnimationFrame) and never blocks: whole packets only,
// the rest waits for the next frame. The game side runs on workers and blocks on a full ring.
// Keyboard and gamepad are read here and published through the ring header, like the Mac host.

#include "../src/lib/gs/ps2_live_ring.h"

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>

#include "BasicBlock.h"
#include "FrameDump.h"
#include "Jitter_CodeGen_Wasm.h"
#include "MIPS.h"
#include "MemoryUtils.h"
#include "Ps2Const.h"
#include "ee/DMAC.h"
#include "ee/GIF.h"
#include "ee/INTC.h"
#include "ee/MA_VU.h"
#include "ee/Vif.h"
#include "ee/Vpu.h"
#include "ee/VuExecutor.h"
#include "gs/GSH_OpenGL/GSH_OpenGL.h"
#include "gs/GsPixelFormats.h"
#include "DefaultAppConfig.h" // CAppConfig::GetBasePath, defined once per Play! app

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <map>
#include <atomic>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

extern "C" uint32 LWL_Proxy(uint32, uint32, CMIPS*);
extern "C" uint32 LWR_Proxy(uint32, uint32, CMIPS*);
extern "C" uint64 LDL_Proxy(uint32, uint64, CMIPS*);
extern "C" uint64 LDR_Proxy(uint32, uint64, CMIPS*);
extern "C" void SWL_Proxy(uint32, uint32, CMIPS*);
extern "C" void SWR_Proxy(uint32, uint32, CMIPS*);
extern "C" void SDL_Proxy(uint32, uint64, CMIPS*);
extern "C" void SDR_Proxy(uint32, uint64, CMIPS*);

EM_JS_DEPS(ps2xShaderList, "$stringToNewUTF8,$UTF8ToString");

// The shader list kept by an earlier session ("hex,hex,..."), read from IndexedDB (GL thread)
extern "C" EMSCRIPTEN_KEEPALIVE void ps2xPrecompileShaderList(char* list);

namespace
{
	// PCSX2 GS dump packet types and the live extensions (gs_dump_writer.cpp).
	constexpr uint8_t kTypeTransfer = 0;
	constexpr uint8_t kTypeVSync = 1;
	constexpr uint8_t kTypeReadFifo2 = 2;
	constexpr uint8_t kTypeRegisters = 3;
	constexpr uint8_t kTypeLiveVif1 = 0x10;
	constexpr uint8_t kTypeLiveVif1Reg = 0x11;
	constexpr uint8_t kPath2 = 1, kPath3 = 2, kPath1New = 3;
	constexpr uint32_t kPrivRegsSize = 8192;

	// Where VIF1 data is staged in the emulated EE RAM for CVif::ReceiveDMA (end of the 32 MB).
	constexpr uint32_t kVifStageAddr = 0x01F00000;
	constexpr uint32_t kVifStageSize = 0x00100000;

	class CGSH_Web : public CGSH_OpenGL
	{
	public:
		explicit CGSH_Web(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context)
		    : CGSH_OpenGL(false) // not threaded: everything runs on the page's main thread
		    , m_context(context)
		{
		}

		// Runs the GS calls queued by the GIF / vblank (draws, flip) on this thread.
		void Pump()
		{
			ProcessPendingCalls();
		}

	protected:
		void InitializeImpl() override
		{
			emscripten_webgl_make_context_current(m_context);
			CGSH_OpenGL::InitializeImpl();
		}
	public:
		bool debug = false;
		uint64_t regCounts[0x80] = {};
		bool traceOn = false;
		uint32_t traceVertexRun = 0, traceLines = 0, traceWb = 0;
		std::map<uint64, uint64_t> regValues[0x80];

	protected:
		void WriteRegisterImpl(uint8 reg, uint64 value) override
		{
			if(!debug)
			{
				CGSH_OpenGL::WriteRegisterImpl(reg, value);
				return;
			}
			regCounts[reg & 0x7F]++;
			if(traceOn)
			{
				const bool vertex = reg == 0x01 || reg == 0x02 || reg == 0x03 || reg == 0x04 || reg == 0x05 || reg == 0x0C || reg == 0x0D;
				if(vertex && traceVertexRun > 8)
					traceVertexRun++;
				else
				{
					if(!vertex && traceVertexRun > 8)
						std::printf("[trace]   ... %u vertex writes\n", traceVertexRun - 8);
					traceVertexRun = vertex ? traceVertexRun + 1 : 0;
					if(traceLines++ < 4000)
						std::printf("[trace] %02x %016llx%s\n", reg, (unsigned long long)value, m_framebufferWriteBacks != traceWb ? " (after write-back)" : "");
					traceWb = m_framebufferWriteBacks;
				}
			}
			if(reg == 0x06 || reg == 0x07 || reg == 0x4C || reg == 0x4D || reg == 0x4E || reg == 0x4F || reg == 0x00 || reg == 0x50 || reg == 0x52)
				regValues[reg][value]++;
			CGSH_OpenGL::WriteRegisterImpl(reg, value);
		}
		void PresentBackbuffer() override
		{
			// The browser presents the canvas when the animation frame returns.
		}

	private:
		EMSCRIPTEN_WEBGL_CONTEXT_HANDLE m_context;
	};

	struct alignas(16) Host
	{
		ps2live::RingHeader* ring = nullptr;
		uint8_t* ringData = nullptr;
		uint64_t ringCapacity = 0;
		bool headerDone = false;

		uint8* ram = nullptr;
		uint8* spr = nullptr;
		uint8* vuMem0 = nullptr;
		uint8* vuMem1 = nullptr;
		uint8* microMem1 = nullptr;

		CMIPS ee{MEMORYMAP_ENDIAN_LSBF, true};
		CMIPS vu1{MEMORYMAP_ENDIAN_LSBF};
		CMA_VU maVu1{PS2::VUMEM1SIZE - 1};
		CINTC intc;
		std::unique_ptr<CDMAC> dmac;
		CGSHandler* gs = nullptr;
		CGSH_Web* gsWeb = nullptr;
		std::unique_ptr<CGIF> gif;
		std::shared_ptr<CVpu> vpu1;

		std::vector<uint8_t> packet;
		std::vector<uint8_t> vifCarry; // VIF1 bytes not yet a whole quadword
		std::vector<uint8_t> privRegs = std::vector<uint8_t>(kPrivRegsSize, 0);
		uint64_t lastSmode2 = ~0ull;

		uint32_t frames = 0;
		double statsStart = 0.0;
		// Debug counters (printed every 2 s from inside the packet loop).
		uint64_t nVif = 0, nVifReg = 0, nXfer = 0, nVsync = 0, nRegs = 0, nFifo = 0;
		double vuMs = 0.0, gsMs = 0.0, debugStart = 0.0;
		double glMs = 0.0, glMaxMs = 0.0, rafMaxMs = 0.0, lastRaf = 0.0;
		uint32_t rafs = 0;
		uint32_t hdLoadedBefore = 0;
		uint64_t vuSlices = 0;
		uint64_t drawCalls = 0;
		uint64_t totalVsyncs = 0;
		double vblankWaitMs = 0.0, idleMs = 0.0;
		uint32 presentWidth = 0, presentHeight = 0;
		uint64_t flips = 0;
		Framework::CSignal<void()>::Connection flipConnection;
		uint64_t pathBytes[4] = {};
		uint64_t xgkicks = 0;
		uint64_t vuStarts = 0;
		std::map<uint32_t, uint64_t> vifRegWrites; // address -> count (last value in vifRegLast)
		std::map<uint32_t, uint32_t> vifRegLast;
		CVpu::VuStateChangedEvent::Connection vuStateConnection;
		CGSHandler::NewFrameEvent::Connection newFrameConnection;

		// The GIF thread (GifThread): the VIF1/VU1 worker queues everything for the GIF and the
		// GS here, in order, and goes on with the next microprogram meanwhile
		struct GifItem
		{
			uint8_t kind = 0;
			uint8_t path = 0;
			uint32_t value = 0;
			std::vector<uint8_t> data;
			void* ptr = nullptr;
			bool* done = nullptr;
		};
		std::mutex gifMutex;
		std::condition_variable gifHasWork, gifHasRoom, gifDone;
		std::deque<GifItem> gifQueue;
		size_t gifQueuedBytes = 0;
		size_t gifUnsignalledBytes = 0; // queued since the GIF thread was last woken
		bool gifWaiting = false;        // the GIF thread sleeps on gifHasWork
		bool gifProducerWaiting = false;
		std::deque<std::pair<uint32_t, std::vector<uint8_t>>> gifDeferred; // waiting for another path's packet
		double gifIdleMs = 0.0, gifQueueWaitMs = 0.0;
		std::unique_ptr<CGIF::IAsyncSink> gifSink;
	};

	Host* g_host = nullptr;
	EMSCRIPTEN_WEBGL_CONTEXT_HANDLE g_context = 0;

	// --- input -----------------------------------------------------------------------------

	// libpad bit order (active high in the ring): 0 SELECT 1 L3 2 R3 3 START 4 UP 5 RIGHT 6 DOWN
	// 7 LEFT 8 L2 9 R2 10 L1 11 R1 12 TRIANGLE 13 CIRCLE 14 CROSS 15 SQUARE.
	std::atomic<uint32_t> g_keyButtons{0};
	std::atomic<uint32_t> g_keyStick{0}; // bit0 left, bit1 right, bit2 up, bit3 down

	uint32_t KeyBit(const char* code, uint32_t* stick)
	{
		struct Map { const char* code; uint32_t bit; uint32_t stick; };
		static const Map kMap[] = {
			{"ArrowUp", 1u << 4, 0}, {"ArrowRight", 1u << 5, 0}, {"ArrowDown", 1u << 6, 0}, {"ArrowLeft", 1u << 7, 0},
			{"KeyZ", 1u << 15, 0}, {"KeyX", 1u << 14, 0}, {"KeyC", 1u << 13, 0}, {"KeyV", 1u << 12, 0},
			{"KeyQ", 1u << 10, 0}, {"KeyE", 1u << 11, 0}, {"Digit1", 1u << 8, 0}, {"Digit3", 1u << 9, 0},
			{"Enter", 1u << 3, 0}, {"Backspace", 1u << 0, 0}, {"ShiftRight", 1u << 0, 0},
			{"ControlLeft", 1u << 1, 0}, {"ControlRight", 1u << 1, 0},
			{"KeyA", 0, 1}, {"KeyD", 0, 2}, {"KeyW", 0, 4}, {"KeyS", 0, 8},
		};
		for(const Map& m : kMap)
		{
			if(std::strcmp(code, m.code) == 0)
			{
				*stick = m.stick;
				return m.bit;
			}
		}
		*stick = 0;
		return 0;
	}

	bool g_debug = false; // <page>?debug: GS statistics every 2 s, F8/F9 dumps
	int g_scale = 2;      // internal resolution (decided on the page thread, from the URL)
	bool g_hd = true;     // HD texture pack (data/hd/): on unless <page>?hd=0 (start screen setting)
	bool g_halfRate = false; // picture at 30 fps (the game at 60): <page>?fps=30
	bool g_fsr = true;       // FSR 1 upscaling to the window: on unless <page>?fsr=0 (start screen setting)
	// ?vulocals=1: VU1 context fields kept in wasm locals for whole functions. Off: measured slower in a
	// match (VU1 worker ~50% vs ~36%: small blocks with many exits flush every written field at each)
	bool g_vuContextLocals = false;
	// ?vumodules=1: merge a micro memory image's VU1 blocks into one wasm instance. Off: 2.2x blocks/s in a
	// bench but no gain in a match (VU1 ~36.5% vs ~36.8%, game thread higher)
	bool g_vuModuleGroups = false;
	bool g_vuFlagAnalysis = true; // ?vuflags=0: VU1 flags maintained even when nothing reads them
	bool g_vuFlagTracking = true; // ?vuflagtrack=0: VU1 flag reads always scan the whole pipeline
	bool g_vuSuperblocks = true; // ?superblocks=0: one VU1 basic block per compiled function
	bool g_vuStats = false;  // ?vustats=1: VU1 block transition statistics (use with ?chain=0)
	int g_vuSlowPercent = 0; // ?vuslow=N: test aid, see RunVu1
	bool g_vuDump = false;   // ?vudump=1 (with ?chain=0&vustats=1): Module._ps2xVuDump() gives the hottest VU1 blocks' code
	std::mutex g_vuDumpMutex;
	std::vector<uint8_t> g_vuDumpBlob;
	int g_vuChainParam = 1;  // VU1 block chaining: 1 = tail calls if available, else dispatcher; 0 = off (?chain=0); 2 = dispatcher (?chain=dispatch)
	ps2live::RingHeader* g_ring = nullptr;
	// Canvas size in device pixels, measured on the page thread (the GL thread can't read CSS)
	std::atomic<uint32_t> g_wantedWidth{0};
	std::atomic<uint32_t> g_wantedHeight{0};
	int g_traceState = 0; // F9: 1 = start at the next vsync, 2 = tracing this frame

	EM_BOOL OnKey(int eventType, const EmscriptenKeyboardEvent* e, void*)
	{
		if(eventType == EMSCRIPTEN_EVENT_KEYDOWN && std::strcmp(e->code, "F9") == 0 && g_traceState == 0)
			g_traceState = 1;
		uint32_t stick = 0;
		const uint32_t bit = KeyBit(e->code, &stick);
		if(g_debug)
			std::printf("[pad] %s %s -> bit %08x stick %x\n", eventType == EMSCRIPTEN_EVENT_KEYDOWN ? "down" : "up", e->code, bit, stick);
		if(!bit && !stick)
			return EM_FALSE;
		if(eventType == EMSCRIPTEN_EVENT_KEYDOWN)
		{
			g_keyButtons |= bit;
			g_keyStick |= stick;
		}
		else
		{
			g_keyButtons &= ~bit;
			g_keyStick &= ~stick;
		}
		return EM_TRUE; // no page scrolling with the arrows
	}

	EM_BOOL OnBlur(int, const EmscriptenFocusEvent*, void*)
	{
		g_keyButtons = 0;
		g_keyStick = 0;
		return EM_FALSE;
	}

	uint32_t AxisByte(double value)
	{
		const int v = static_cast<int>(128.0 + value * 127.5);
		return static_cast<uint32_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
	}

	// Keyboard + first gamepad (W3C standard mapping) into the ring header.
	void PublishPad(ps2live::RingHeader* ring)
	{
		uint32_t buttons = g_keyButtons.load();
		const uint32_t stick = g_keyStick.load();
		uint32_t lx = (stick & 1) ? 0x00 : ((stick & 2) ? 0xFF : 0x80);
		uint32_t ly = (stick & 4) ? 0x00 : ((stick & 8) ? 0xFF : 0x80);
		uint32_t rx = 0x80, ry = 0x80;

		if(emscripten_sample_gamepad_data() == EMSCRIPTEN_RESULT_SUCCESS && emscripten_get_num_gamepads() > 0)
		{
			EmscriptenGamepadEvent pad;
			for(int i = 0; i < emscripten_get_num_gamepads(); i++)
			{
				if(emscripten_get_gamepad_status(i, &pad) != EMSCRIPTEN_RESULT_SUCCESS || !pad.connected)
					continue;
				// "standard" mapping, and also controllers the browser couldn't map (Firefox on macOS,
				// some third-party pads): they nearly always follow the same order.
				if(pad.numButtons >= 4)
				{
					// Standard mapping: 0 A 1 B 2 X 3 Y 4 LB 5 RB 6 LT 7 RT 8 Back 9 Start
					// 10 L3 11 R3 12 Up 13 Down 14 Left 15 Right.
					static const int kBitForButton[16] = {14, 13, 15, 12, 10, 11, 8, 9, 0, 3, 1, 2, 4, 6, 7, 5};
					for(int b = 0; b < 16 && b < pad.numButtons; b++)
						if(pad.digitalButton[b])
							buttons |= 1u << kBitForButton[b];
					if(!stick && pad.numAxes >= 2)
					{
						lx = AxisByte(pad.axis[0]);
						ly = AxisByte(pad.axis[1]);
					}
					if(pad.numAxes >= 4)
					{
						rx = AxisByte(pad.axis[2]);
						ry = AxisByte(pad.axis[3]);
					}
				}
				break;
			}
		}
		ring->padButtons = buttons;
		ring->padAxes = lx | (ly << 8) | (rx << 16) | (ry << 24);
		ring->padSequence = ring->padSequence + 1;
	}

	// --- ring reading ------------------------------------------------------------------------

	// The indices are atomics: the producer publishes writePos with a release store after copying
	// the bytes, and this acquire load makes those bytes visible here. With plain loads, ARM
	// (phones, Apple silicon) could serve the packet bytes before the new writePos, and the reader
	// saw a stale packet id ("unknown packet").
	uint64_t Available(Host& h)
	{
		const int64_t w = __atomic_load_n(&h.ring->writePos, __ATOMIC_ACQUIRE);
		return static_cast<uint64_t>(w - h.ring->readPos);
	}

	// Copies size bytes at offset `skip` past the read position, without consuming them.
	void Peek(Host& h, uint64_t skip, void* dst, uint64_t size)
	{
		uint8_t* out = static_cast<uint8_t*>(dst);
		uint64_t pos = static_cast<uint64_t>(h.ring->readPos) + skip;
		while(size)
		{
			const uint64_t offset = pos % h.ringCapacity;
			const uint64_t chunk = std::min(size, h.ringCapacity - offset);
			std::memcpy(out, h.ringData + offset, chunk);
			out += chunk;
			pos += chunk;
			size -= chunk;
		}
	}

	void Consume(Host& h, uint64_t size)
	{
		__atomic_store_n(&h.ring->readPos, h.ring->readPos + static_cast<int64_t>(size), __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST); // readPos store before the producerWaiting load
		if(h.ring->producerWaiting)
			ps2live::eventSet(&ps2live::ringEvents(h.ring)->space);
	}

	template <typename T>
	T PeekValue(Host& h, uint64_t skip)
	{
		T value;
		Peek(h, skip, &value, sizeof(T));
		return value;
	}

	// --- GS / VIF1 ---------------------------------------------------------------------------

	// PS2MEM_GS layout (as PCSX2 dumps it) -> Play!'s privileged register writes (0x12000000 + offset).
	void ApplyPrivRegisters(Host& h)
	{
		static const uint32_t kRegs[] = {0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0x1010};
		for(uint32_t offset : kRegs)
		{
			uint64_t value;
			std::memcpy(&value, h.privRegs.data() + offset, sizeof(value));
			h.gs->WritePrivRegister(0x12000000 + offset, static_cast<uint32_t>(value));
			h.gs->WritePrivRegister(0x12000000 + offset + 4, static_cast<uint32_t>(value >> 32));
		}
		{
			// Display changes (PMODE, SMODE2, DISPFB1/2, DISPLAY1/2), for the "flashes" hunt
			static uint64_t s_last[6] = {};
			static int s_logged = 0;
			static const uint32_t kShown[6] = {0x00, 0x20, 0x70, 0x80, 0x90, 0xA0};
			for(int i = 0; i < 6; i++)
			{
				uint64_t value;
				std::memcpy(&value, h.privRegs.data() + kShown[i], sizeof(value));
				if(value != s_last[i] && s_logged < 400)
				{
					s_logged++;
					std::printf("[display] vsync %llu reg %02x: %llx -> %llx\n", (unsigned long long)h.totalVsyncs, kShown[i],
					            (unsigned long long)s_last[i], (unsigned long long)value);
					s_last[i] = value;
				}
			}
		}
		uint64_t smode2;
		std::memcpy(&smode2, h.privRegs.data() + 0x20, sizeof(smode2));
		if(smode2 != h.lastSmode2)
		{
			h.lastSmode2 = smode2;
			// NTSC (the game is SLUS); SMODE2: bit 0 INT (interlaced), bit 1 FFMD (frame mode).
			h.gs->SetCrt((smode2 & 1) != 0, 2, (smode2 & 2) != 0);
		}
	}

	enum : uint8_t
	{
		kGifPackets = 1,
		kGifVSync,
		kGifReadFifo2,
		kGifPrivRegs,
		kGifPath3Mask,
		kGifReadImage,
	};
	constexpr size_t kGifQueueLimit = 16u << 20; // the VU1 worker waits beyond this (a few frames' worth)

	// Waking another thread is expensive in WebAssembly (it cost the VU1 worker ~16% when done for
	// each of the hundreds of packets per frame): the GIF thread is woken at frame ends, for work
	// someone waits for, and when enough has piled up; it drains everything queued each time.
	constexpr size_t kGifWakeBytes = 256u << 10;

	void GifEnqueue(Host& h, Host::GifItem&& item)
	{
		const bool urgent = (item.kind == kGifVSync) || (item.kind == kGifReadImage) || (item.kind == kGifReadFifo2);
		std::unique_lock<std::mutex> lock(h.gifMutex);
		if(h.gifQueuedBytes > kGifQueueLimit)
		{
			const double waitStart = emscripten_get_now();
			if(h.gifWaiting)
			{
				h.gifWaiting = false;
				h.gifHasWork.notify_one();
			}
			h.gifProducerWaiting = true;
			h.gifHasRoom.wait(lock, [&]() { return h.gifQueuedBytes <= kGifQueueLimit / 2; });
			h.gifProducerWaiting = false;
			h.gifQueueWaitMs += emscripten_get_now() - waitStart;
		}
		const size_t bytes = item.data.size() + 64;
		h.gifQueuedBytes += bytes;
		h.gifUnsignalledBytes += bytes;
		h.gifQueue.push_back(std::move(item));
		const bool wake = h.gifWaiting && (urgent || (h.gifUnsignalledBytes >= kGifWakeBytes));
		if(wake)
		{
			h.gifWaiting = false;
			h.gifUnsignalledBytes = 0;
		}
		lock.unlock();
		if(wake) h.gifHasWork.notify_one();
	}

	void GifEnqueuePackets(Host& h, uint32_t pathIndex, const uint8_t* data, uint32_t size)
	{
		Host::GifItem item;
		item.kind = kGifPackets;
		item.path = static_cast<uint8_t>(pathIndex);
		item.data.assign(data, data + size);
		GifEnqueue(h, std::move(item));
	}

	// Bytes of the GIF packet (tags up to the one with EOP, and their data) at `start` in VU1 data
	// memory, which it may wrap around. XGKICK hands the GIF a packet the VU program may overwrite
	// right after, so the worker copies exactly that much.
	uint32_t GifPacketLength(const uint8_t* memory, uint32_t memorySize, uint32_t start)
	{
		uint32_t offset = 0;
		while(offset < memorySize)
		{
			uint64_t tag;
			std::memcpy(&tag, memory + ((start + offset) % memorySize), sizeof(tag));
			const uint32_t loops = static_cast<uint32_t>(tag & 0x7FFF);
			const bool eop = ((tag >> 15) & 1) != 0;
			const uint32_t flag = static_cast<uint32_t>((tag >> 58) & 3);
			uint32_t regs = static_cast<uint32_t>(tag >> 60);
			if(regs == 0) regs = 16;
			offset += 16;
			if(flag == 0)
				offset += loops * regs * 16; // PACKED
			else if(flag == 1)
				offset += ((loops * regs + 1) / 2) * 16; // REGLIST
			else
				offset += loops * 16; // IMAGE
			if(eop) break;
		}
		return std::min(offset, memorySize);
	}

	void GifKick(Host& h, uint32_t value)
	{
		const uint32_t start = (value & 0x3FF) * 16;
		const uint32_t length = GifPacketLength(h.vuMem1, static_cast<uint32_t>(PS2::VUMEM1SIZE), start);
		Host::GifItem item;
		item.kind = kGifPackets;
		item.path = 1;
		item.data.resize(length);
		const uint32_t first = std::min<uint32_t>(length, static_cast<uint32_t>(PS2::VUMEM1SIZE) - start);
		std::memcpy(item.data.data(), h.vuMem1 + start, first);
		std::memcpy(item.data.data() + first, h.vuMem1, length - first);
		GifEnqueue(h, std::move(item));
	}

	// GIF thread: packets of one path; if another path is in the middle of a packet the GIF won't
	// take them yet, so they wait (in order) until that packet's end arrives
	bool GifTryPackets(Host& h, uint32_t pathIndex, std::vector<uint8_t>& data, uint32_t& done)
	{
		while(done < data.size())
		{
			const uint32_t size = static_cast<uint32_t>(data.size());
			const uint32_t n = h.gif->ProcessMultiplePackets(data.data(), size, done, size, CGsPacketMetadata(pathIndex));
			if(n == 0) return false;
			done += n;
		}
		return true;
	}

	void GifRunItem(Host& h, Host::GifItem& item)
	{
		switch(item.kind)
		{
		case kGifPackets:
			h.gifDeferred.emplace_back(item.path, std::move(item.data));
			break;
		case kGifVSync:
		{
			if(g_traceState == 2)
			{
				h.gsWeb->traceOn = false;
				g_traceState = 0;
				std::printf("[trace] end\n");
			}
			else if(g_traceState == 1)
			{
				g_traceState = 2;
				h.gsWeb->traceOn = true;
				h.gsWeb->traceLines = 0;
				std::printf("[trace] begin\n");
			}
			// Queues the frame's end and the flip for the GL thread. With two frames already
			// queued (Play!'s MAX_INFLIGHT_FRAMES) this waits: the picture never lags far behind.
			const double waitStart = emscripten_get_now();
			h.gs->SetVBlank();
			h.gs->ResetVBlank();
			h.vblankWaitMs += emscripten_get_now() - waitStart;
			break;
		}
		case kGifReadFifo2:
		{
			std::vector<uint8_t> discard((static_cast<size_t>(item.value) + 1) * 16);
			h.gs->ReadImageData(discard.data(), item.value * 16);
			h.gs->SendGSCall([]() {}, true, true); // the GL thread has read it: the buffer can go
			break;
		}
		case kGifPrivRegs:
			std::memcpy(h.privRegs.data(), item.data.data(), std::min(item.data.size(), h.privRegs.size()));
			ApplyPrivRegisters(h);
			break;
		case kGifPath3Mask:
			h.gif->SetPath3Masked(item.value != 0);
			break;
		case kGifReadImage:
		{
			h.gs->ReadImageData(item.ptr, item.value);
			{
				std::lock_guard<std::mutex> lock(h.gifMutex);
				*item.done = true;
			}
			h.gifDone.notify_all();
			break;
		}
		}
		// Packets in arrival order, except that while a path is in the middle of a packet the GIF
		// only takes that path's data (its continuation may come after other paths' packets)
		while(!h.gifDeferred.empty())
		{
			auto next = h.gifDeferred.begin();
			const uint32_t activePath = h.gif->GetActivePath();
			if(activePath != 0)
			{
				next = std::find_if(h.gifDeferred.begin(), h.gifDeferred.end(),
				                    [activePath](const auto& packets) { return packets.first == activePath; });
				if(next == h.gifDeferred.end())
					break; // the rest of that packet hasn't arrived yet
			}
			uint32_t done = 0;
			if(GifTryPackets(h, next->first, next->second, done))
			{
				h.gifDeferred.erase(next);
			}
			else
			{
				next->second.erase(next->second.begin(), next->second.begin() + done);
				if(done == 0)
				{
					std::printf("[webgs] GIF path %u refused while path %u is active\n", next->first, activePath);
					h.gifDeferred.erase(next); // can't happen; don't wedge the GIF
				}
			}
		}
	}

	void* GifThread(void* arg)
	{
		Host& h = *static_cast<Host*>(arg);
		std::deque<Host::GifItem> batch;
		for(;;)
		{
			{
				std::unique_lock<std::mutex> lock(h.gifMutex);
				if(h.gifQueue.empty())
				{
					const double waitStart = emscripten_get_now();
					h.gifWaiting = true;
					h.gifHasWork.wait(lock, [&]() { return !h.gifWaiting; });
					h.gifIdleMs += emscripten_get_now() - waitStart;
				}
				h.gifWaiting = false;
				h.gifUnsignalledBytes = 0;
				batch.swap(h.gifQueue);
			}
			size_t bytes = 0;
			for(auto& item : batch)
			{
				bytes += item.data.size() + 64; // before: GifRunItem may move the data away
				GifRunItem(h, item);
			}
			batch.clear();
			bool producerWaiting;
			{
				std::lock_guard<std::mutex> lock(h.gifMutex);
				h.gifQueuedBytes -= bytes;
				producerWaiting = h.gifProducerWaiting;
			}
			if(producerWaiting) h.gifHasRoom.notify_all();
		}
		return nullptr;
	}

	// What Play!'s VIF1 sends to the GIF (DIRECT, MSKPATH3, image read-backs), through the queue
	class GifSink : public CGIF::IAsyncSink
	{
	public:
		explicit GifSink(Host& host)
		    : m_host(host)
		{
		}
		void QueuePackets(const uint8* data, uint32 size, uint32 pathIndex) override
		{
			GifEnqueuePackets(m_host, pathIndex, data, size);
		}
		void QueuePath3Mask(bool masked) override
		{
			Host::GifItem item;
			item.kind = kGifPath3Mask;
			item.value = masked ? 1 : 0;
			GifEnqueue(m_host, std::move(item));
		}
		void ReadImageData(void* data, uint32 size) override
		{
			bool done = false;
			Host::GifItem item;
			item.kind = kGifReadImage;
			item.ptr = data;
			item.value = size;
			item.done = &done;
			GifEnqueue(m_host, std::move(item));
			std::unique_lock<std::mutex> lock(m_host.gifMutex);
			m_host.gifDone.wait(lock, [&]() { return done; });
		}

	private:
		Host& m_host;
	};

	void RunVu1(Host& h)
	{
		// The clock is a call out to JavaScript (~1.5% of the worker at a microprogram run's rate):
		// timed only for the ?debug statistics, its only reader
		const double start = g_debug ? emscripten_get_now() : 0.0;
		for(int i = 0; i < 100000 && h.vpu1->IsVuRunning(); i++)
		{
			h.vpu1->Execute(5000);
			h.vuSlices++;
		}
		if(g_debug)
			h.vuMs += emscripten_get_now() - start;
		if(g_vuStats)
		{
			// ?vustats=1 (with ?chain=0): how VU1 blocks follow each other, for superblocks.
			static double s_last = 0.0;
			const double now = emscripten_get_now();
			if(s_last == 0.0)
				s_last = now;
			else if(now - s_last >= 5000.0)
			{
				const auto stats = static_cast<CVuExecutor*>(h.vu1.m_executor.get())->TakeBlockStats();
				const double n = static_cast<double>(std::max<uint64_t>(stats.entries, 1));
				std::printf("[webgs] VU1 blocks: %.0f entries/s, %.1f instructions each, next block: fall-through %.0f%%, same block %.0f%%, "
				            "most frequent successor %.0f%% (%u blocks)\n",
				            stats.entries * 1000.0 / (now - s_last), stats.instructions / n, 100.0 * stats.fallThrough / n,
				            100.0 * stats.sameBlock / n, 100.0 * stats.dominantSuccessor / n, stats.blocks);
				if(g_vuDump)
				{
					auto blob = static_cast<CVuExecutor*>(h.vu1.m_executor.get())->DumpHotBlocks(40);
					std::lock_guard<std::mutex> lock(g_vuDumpMutex);
					g_vuDumpBlob = std::move(blob);
				}
				s_last = now;
			}
		}
	}

	void DebugStats(Host& h)
	{
		const double now = emscripten_get_now();
		if(now - h.debugStart < 2000.0)
			return;
		uint64_t pmode = 0, dispfb1 = 0, display1 = 0;
		std::memcpy(&pmode, h.privRegs.data() + 0x00, 8);
		std::memcpy(&dispfb1, h.privRegs.data() + 0x70, 8);
		std::memcpy(&display1, h.privRegs.data() + 0x80, 8);
		std::printf("[webgs] 2s: draws %llu, PMODE %llx DISPFB1 %llx DISPLAY1 %llx\n", (unsigned long long)h.drawCalls,
		            (unsigned long long)pmode, (unsigned long long)dispfb1, (unsigned long long)display1);
		h.drawCalls = 0;
		{
			// What is on screen: flips, GS RAM where DISPFB1 points, and the canvas centre.
			const uint32_t fbp = static_cast<uint32_t>(dispfb1 & 0x1FF) * 8192u;
			const uint8* gsRam = h.gs->GetRam();
			uint64_t nonzero = 0, sum = 0;
			for(uint32_t i = 0; i < 640u * 448u * 4u && fbp + i < 4u * 1024u * 1024u; i += 4)
			{
				const uint32_t v = gsRam[fbp + i] | (gsRam[fbp + i + 1] << 8) | (gsRam[fbp + i + 2] << 16);
				nonzero += v != 0;
				sum += v;
			}
			uint64_t ramNonzero = 0;
			uint32_t firstNz = 0xFFFFFFFF, lastNz = 0;
			for(uint32_t i = 0; i < 4u * 1024u * 1024u; i += 4)
			{
				if(*reinterpret_cast<const uint32_t*>(gsRam + i) != 0)
				{
					ramNonzero++;
					if(firstNz == 0xFFFFFFFF)
						firstNz = i;
					lastNz = i;
				}
			}
			const uint64* r = h.gs->GetRegisters();
			std::printf("[webgs] 2s: gs ram nonzero words %llu [%x..%x], BITBLTBUF %llx TRXPOS %llx TRXREG %llx TRXDIR %llx\n",
			            (unsigned long long)ramNonzero, firstNz, lastNz, (unsigned long long)r[0x50], (unsigned long long)r[0x51],
			            (unsigned long long)r[0x52], (unsigned long long)r[0x53]);
			uint8_t px[4] = {};
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			int cw = 0, ch = 0;
			emscripten_get_canvas_element_size("#canvas", &cw, &ch);
			glReadPixels(cw / 2, ch / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			std::printf("[webgs] 2s: flips %llu, gs ram @%x nonzero %llu sum %llx, canvas %dx%d centre %02x%02x%02x glerr %x\n",
			            (unsigned long long)h.flips, fbp, (unsigned long long)nonzero, (unsigned long long)sum, cw, ch, px[0], px[1], px[2],
			            glGetError());
			h.flips = 0;
		}
		const uint64* gsRegs = h.gs->GetRegisters();
		std::printf("[webgs] 2s: path1 %llu B (xgkick %llu) path2 %llu B path3 %llu B, GS PRIM %llx FRAME_1 %llx XYZ2 %llx\n",
		            (unsigned long long)h.pathBytes[1], (unsigned long long)h.xgkicks, (unsigned long long)h.pathBytes[2],
		            (unsigned long long)h.pathBytes[3], (unsigned long long)gsRegs[0x00], (unsigned long long)gsRegs[0x4C],
		            (unsigned long long)gsRegs[0x05]);
		h.pathBytes[1] = h.pathBytes[2] = h.pathBytes[3] = h.xgkicks = 0;
		std::printf("[webgs] 2s: framebuffer write-backs %u, software sprites %u, hd textures shown %u, loaded %u\n", h.gsWeb->m_framebufferWriteBacks,
		            h.gsWeb->m_softwareSprites, h.gsWeb->m_hdTexturesShown, h.gsWeb->m_hdTexturesLoaded);
		h.gsWeb->m_hdTexturesShown = 0;
		h.gsWeb->m_framebufferWriteBacks = 0;
		h.gsWeb->m_softwareSprites = 0;
		std::printf("[webgs] 2s: gs reg writes:");
		for(int i = 0; i < 0x80; i++)
		{
			if(h.gsWeb->regCounts[i])
				std::printf(" %02x:%llu", i, (unsigned long long)h.gsWeb->regCounts[i]);
			h.gsWeb->regCounts[i] = 0;
		}
		std::printf("\n");
		for(int reg : {0x00, 0x06, 0x07, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x52})
		{
			auto& values = h.gsWeb->regValues[reg];
			std::printf("[webgs] 2s: reg %02x values (%zu):", reg, values.size());
			int shown = 0;
			for(const auto& [value, count] : values)
				if(shown++ < 64)
					std::printf(" %llx x%llu", (unsigned long long)value, (unsigned long long)count);
			std::printf("\n");
			values.clear();
		}
		std::printf("[webgs] 2s: vu starts %llu, VIF1 STAT %08x, reg writes:", (unsigned long long)h.vuStarts,
		            h.vpu1->GetVif().GetRegister(0x10003C00));
		for(const auto& [address, count] : h.vifRegWrites)
			std::printf(" %08x x%llu (last %08x)", address, (unsigned long long)count, h.vifRegLast[address]);
		std::printf("\n");
		h.vuStarts = 0;
		h.vifRegWrites.clear();
		std::printf("[webgs] 2s: vif %llu (vu %.0f ms, %llu slices) vifreg %llu xfer %llu vsync %llu regs %llu fifo %llu gs %.0f ms, ring pending %lld KB, vu running %d\n",
		            (unsigned long long)h.nVif, h.vuMs, (unsigned long long)h.vuSlices, (unsigned long long)h.nVifReg,
		            (unsigned long long)h.nXfer, (unsigned long long)h.nVsync, (unsigned long long)h.nRegs,
		            (unsigned long long)h.nFifo, h.gsMs, (long long)(Available(h) / 1024), h.vpu1->IsVuRunning() ? 1 : 0);
		std::printf("[webgs] 2s: worker waited %.0f ms at vblanks, %.0f ms for data\n", h.vblankWaitMs, h.idleMs);
		h.vblankWaitMs = h.idleMs = 0.0;
		h.nVif = h.nVifReg = h.nXfer = h.nVsync = h.nRegs = h.nFifo = h.vuSlices = 0;
		h.vuMs = h.gsMs = 0.0;
		h.debugStart = now;
	}

	// Feeds whole quadwords of the game's VIF1 stream; a VIF waiting for the VU gets it run.
	void FeedVif1Work(Host& h, const uint8_t* bytes, uint32_t size);

	void FeedVif1(Host& h, const uint8_t* bytes, uint32_t size)
	{
		if(g_vuSlowPercent <= 0)
			return FeedVif1Work(h, bytes, size);
		// ?vuslow=N (tests): VIF1/VU1 work takes N% longer, to reproduce a phone's saturated worker
		const double start = emscripten_get_now();
		FeedVif1Work(h, bytes, size);
		const double until = emscripten_get_now() + (emscripten_get_now() - start) * g_vuSlowPercent / 100.0;
		while(emscripten_get_now() < until)
		{
		}
	}

	void FeedVif1Work(Host& h, const uint8_t* bytes, uint32_t size)
	{
		static int s_dumped = 0;
		if(s_dumped < 12 && size >= 16)
		{
			s_dumped++;
			uint32_t w[8] = {};
			std::memcpy(w, bytes, std::min<uint32_t>(size, sizeof(w)));
			std::printf("[webgs] vif1 #%d size %u carry %zu: %08x %08x %08x %08x %08x %08x %08x %08x\n", s_dumped, size,
			            h.vifCarry.size(), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		}
		h.vifCarry.insert(h.vifCarry.end(), bytes, bytes + size);
		const uint32_t whole = static_cast<uint32_t>(h.vifCarry.size()) & ~15u;
		CVif& vif = h.vpu1->GetVif();
		uint32_t done = 0;
		while(done < whole)
		{
			const uint32_t chunk = std::min(whole - done, kVifStageSize);
			std::memcpy(h.ram + kVifStageAddr, h.vifCarry.data() + done, chunk);
			const uint32_t qwc = chunk / 16;
			uint32_t consumed = 0;
			int stalls = 0;
			while(consumed < qwc)
			{
				const uint32_t n = vif.ReceiveDMA(kVifStageAddr + consumed * 16, qwc - consumed, Dmac::CChannel::CHCR_DIR_FROM, false);
				static int s_logged = 0;
				if(s_logged < 12)
				{
					s_logged++;
					std::printf("[webgs] ReceiveDMA qwc %u -> %u, VIF STAT %08x, vu running %d\n", qwc - consumed, n,
					            vif.GetRegister(0x10003C00), h.vpu1->IsVuRunning() ? 1 : 0);
				}
				consumed += n;
				if(n == 0)
				{
					if(!h.vpu1->IsVuRunning() || ++stalls > 64)
					{
						std::printf("[webgs] VIF1 stuck, dropping %u qwords\n", qwc - consumed);
						consumed = qwc;
						break;
					}
					RunVu1(h);
				}
			}
			done += chunk;
		}
		h.vifCarry.erase(h.vifCarry.begin(), h.vifCarry.begin() + whole);
		RunVu1(h); // MSCAL at the end of the chunk
	}

	void Transfer(Host& h, uint8_t path, const uint8_t* data, uint32_t size)
	{
		const unsigned pathIndex = path == kPath1New ? 1 : path == kPath2 ? 2 : path == kPath3 ? 3 : 0;
		if(!pathIndex || !size)
			return;
		h.pathBytes[pathIndex] += size;
		GifEnqueuePackets(h, pathIndex, data, size); // the GIF thread arbitrates the paths
	}

	// Processes whole packets until a vsync (drawn) or the data runs out. True if a frame was drawn.
	bool ProcessPackets(Host& h)
	{
		if(!h.headerDone)
		{
			if(Available(h) < 8)
				return false;
			const uint32_t crc = PeekValue<uint32_t>(h, 0);
			const uint32_t headerSize = PeekValue<uint32_t>(h, 4);
			uint64_t stateSize = headerSize;
			uint64_t headerBytes = 0;
			if(crc == 0xFFFFFFFFu)
			{
				headerBytes = headerSize;
				if(Available(h) < 8 + headerBytes)
					return false;
				std::vector<uint8_t> header(headerBytes);
				Peek(h, 8, header.data(), headerBytes);
				uint32_t dumpStateSize = 0;
				std::memcpy(&dumpStateSize, header.data() + 4, sizeof(dumpStateSize)); // GSDumpHeader.state_size
				stateSize = dumpStateSize;
			}
			const uint64_t total = 8 + headerBytes + stateSize + kPrivRegsSize;
			if(Available(h) < total)
				return false;
			Host::GifItem regs;
			regs.kind = kGifPrivRegs;
			regs.data.resize(kPrivRegsSize);
			Peek(h, 8 + headerBytes + stateSize, regs.data.data(), kPrivRegsSize);
			Consume(h, total);
			GifEnqueue(h, std::move(regs));
			h.headerDone = true;
			std::printf("[webgs] live GS stream connected\n");
		}

		for(;;)
		{
			const uint64_t avail = Available(h);
			if(avail < 1)
				return false;
			const uint8_t id = PeekValue<uint8_t>(h, 0);
			switch(id)
			{
			case kTypeLiveVif1:
			{
				if(avail < 5)
					return false;
				const uint32_t length = PeekValue<uint32_t>(h, 1);
				if(avail < 5ull + length)
					return false;
				h.packet.resize(length);
				Peek(h, 5, h.packet.data(), length);
				Consume(h, 5ull + length);
				h.nVif++;
				FeedVif1(h, h.packet.data(), length & ~3u);
				break;
			}
			case kTypeLiveVif1Reg:
			{
				if(avail < 9)
					return false;
				const uint32_t address = PeekValue<uint32_t>(h, 1);
				const uint32_t value = PeekValue<uint32_t>(h, 5);
				Consume(h, 9);
				h.nVifReg++;
				h.vifRegWrites[address]++;
				h.vifRegLast[address] = value;
				h.vpu1->GetVif().SetRegister(address, value);
				break;
			}
			case kTypeTransfer:
			{
				if(avail < 6)
					return false;
				const uint8_t path = PeekValue<uint8_t>(h, 1);
				const uint32_t length = PeekValue<uint32_t>(h, 2);
				if(avail < 6ull + length)
					return false;
				h.packet.resize(length);
				Peek(h, 6, h.packet.data(), length);
				Consume(h, 6ull + length);
				h.nXfer++;
				Transfer(h, path, h.packet.data(), length);
				break;
			}
			case kTypeVSync:
			{
				if(avail < 2)
					return false;
				Consume(h, 2);
				h.nVsync++;
				h.totalVsyncs++;
				Host::GifItem item;
				item.kind = kGifVSync;
				GifEnqueue(h, std::move(item));
				return true;
			}
			case kTypeReadFifo2:
			{
				if(avail < 5)
					return false;
				const uint32_t qwc = PeekValue<uint32_t>(h, 1);
				Consume(h, 5);
				h.nFifo++;
				Host::GifItem item;
				item.kind = kGifReadFifo2;
				item.value = qwc;
				GifEnqueue(h, std::move(item));
				break;
			}
			case kTypeRegisters:
			{
				if(avail < 1 + kPrivRegsSize)
					return false;
				Host::GifItem item;
				item.kind = kGifPrivRegs;
				item.data.resize(kPrivRegsSize);
				Peek(h, 1, item.data.data(), kPrivRegsSize);
				Consume(h, 1 + kPrivRegsSize);
				h.nRegs++;
				GifEnqueue(h, std::move(item));
				break;
			}
			default:
				std::printf("[webgs] unknown packet 0x%02X, stopping\n", id);
				h.ring->consumerQuit = 1;
				return false;
			}
		}
	}

	// Follows the canvas' size on the page (window resize, fullscreen): drawing buffer and GS
	// presentation in device pixels.
	void UpdatePresentation(Host& h)
	{
		const uint32 width = g_wantedWidth.load();
		const uint32 height = g_wantedHeight.load();
		if(width == 0 || height == 0 || (width == h.presentWidth && height == h.presentHeight))
			return;
		h.presentWidth = width;
		h.presentHeight = height;
		emscripten_set_canvas_element_size("#canvas", static_cast<int>(width), static_cast<int>(height));
		CGSHandler::PRESENTATION_PARAMS presentation;
		presentation.mode = CGSHandler::PRESENTATION_MODE_FIT;
		presentation.windowWidth = width;
		presentation.windowHeight = height;
		h.gs->SetPresentationParams(presentation);
	}

	EM_BOOL OnAnimationFrame(double time, void*)
	{
		Host& h = *g_host;
		UpdatePresentation(h);
		// The GS calls the worker thread queued (draws, transfers, flips) run here, in the thread
		// that owns the canvas (OffscreenCanvas); the last flip is what the page shows.
		const double gsStart = emscripten_get_now();
		// WebGL state cache, once: Play! sets the whole texture/buffer state for every draw (about
		// 3000 WebGL calls per frame in a match). Each call goes to Chrome's GPU process, which
		// on phones made this thread too slow for 60 fps. Calls that change nothing are dropped
		// here, below all of Play!'s 58 places that touch the state, so none can disagree.
		// It also counts the calls that remain (statistics).
		EM_ASM({
			if (self.ps2xGlWrapped || typeof GLctx === 'undefined' || !GLctx) return;
			self.ps2xGlWrapped = true;
			self.ps2xGlCalls = 0;
			self.ps2xGlMs = 0;
			self.ps2xGlSkipped = 0;
			self.ps2xGlByName = {};
			const gl = GLctx;
			const raw = {};
			const proto = Object.getPrototypeOf(gl);
			for (const name of Object.getOwnPropertyNames(proto)) {
				let original;
				try { original = gl[name]; } catch (e) { continue; }
				if (typeof original !== 'function' || name === 'constructor') continue;
				raw[name] = original.bind(gl);
			}
			const counted = raw;
			const skip = () => { self.ps2xGlSkipped++; };
			let activeUnit = gl.TEXTURE0;
			const boundTextures = new Map(); // unit -> texture (TEXTURE_2D)
			const boundBuffers = new Map();  // target -> buffer
			const boundBases = new Map();    // target:index -> buffer
			let vertexArray = null;
			let program = null;
			let readFramebuffer = null;
			let drawFramebuffer = null;
			const enabled = new Map();
			let viewport = '';
			let scissor = '';
			let colorMask = '';
			let depthMask = null;
			let blendFunc = '';
			let blendEquation = '';
			let depthFunc = null;
			gl.activeTexture = function(unit) { if (unit === activeUnit) return skip(); activeUnit = unit; counted.activeTexture(unit); };
			gl.bindTexture = function(target, texture) {
				if (target === gl.TEXTURE_2D) {
					if (boundTextures.get(activeUnit) === texture) return skip();
					boundTextures.set(activeUnit, texture);
				}
				counted.bindTexture(target, texture);
			};
			gl.texParameteri = function(target, pname, value) {
				const texture = target === gl.TEXTURE_2D ? boundTextures.get(activeUnit) : null;
				if (texture) {
					const params = texture.ps2xParams || (texture.ps2xParams = {});
					if (params[pname] === value) return skip();
					params[pname] = value;
				}
				counted.texParameteri(target, pname, value);
			};
			gl.bindBuffer = function(target, buffer) {
				if (boundBuffers.get(target) === buffer) return skip();
				boundBuffers.set(target, buffer);
				counted.bindBuffer(target, buffer);
			};
			gl.bindBufferBase = function(target, index, buffer) {
				// (It also binds the generic target; skipped, that one keeps its cached value.)
				const key = target + ':' + index;
				if (boundBases.get(key) === buffer) return skip();
				boundBases.set(key, buffer);
				boundBuffers.set(target, buffer);
				counted.bindBufferBase(target, index, buffer);
			};
			// Shader parameter blocks re-sent unchanged: compared with the last upload
			gl.bufferData = function(target, data, usage, offset, length) {
				const buffer = boundBuffers.get(target);
				if (target === gl.UNIFORM_BUFFER && buffer && data && data.buffer && typeof offset === 'number' && length > 0 && length <= 1024) {
					const bytes = new Uint8Array(data.buffer, data.byteOffset + offset, length);
					const last = buffer.ps2xLast;
					if (last && last.length === length && usage === buffer.ps2xUsage) {
						let same = true;
						for (let i = 0; i < length; i++) if (last[i] !== bytes[i]) { same = false; break; }
						if (same) return skip();
					}
					buffer.ps2xLast = bytes.slice();
					buffer.ps2xUsage = usage;
				} else if (buffer) {
					buffer.ps2xLast = null;
				}
				return counted.bufferData.apply(null, arguments);
			};
			gl.bindBufferRange = function(target, index, buffer, offset, size) {
				boundBases.delete(target + ':' + index);
				boundBuffers.set(target, buffer);
				counted.bindBufferRange(target, index, buffer, offset, size);
			};
			gl.bindVertexArray = function(vao) {
				if (vao === vertexArray) return skip();
				vertexArray = vao;
				boundBuffers.delete(gl.ELEMENT_ARRAY_BUFFER);
				counted.bindVertexArray(vao);
			};
			gl.useProgram = function(p) { if (p === program) return skip(); program = p; counted.useProgram(p); };
			gl.bindFramebuffer = function(target, fb) {
				if (target === gl.FRAMEBUFFER) {
					if (fb === drawFramebuffer && fb === readFramebuffer) return skip();
					drawFramebuffer = readFramebuffer = fb;
				} else if (target === gl.DRAW_FRAMEBUFFER) {
					if (fb === drawFramebuffer) return skip();
					drawFramebuffer = fb;
				} else if (target === gl.READ_FRAMEBUFFER) {
					if (fb === readFramebuffer) return skip();
					readFramebuffer = fb;
				}
				counted.bindFramebuffer(target, fb);
			};
			gl.enable = function(cap) { if (enabled.get(cap) === true) return skip(); enabled.set(cap, true); counted.enable(cap); };
			gl.disable = function(cap) { if (enabled.get(cap) === false) return skip(); enabled.set(cap, false); counted.disable(cap); };
			gl.viewport = function(x, y, w, h) { const k = x + ',' + y + ',' + w + ',' + h; if (k === viewport) return skip(); viewport = k; counted.viewport(x, y, w, h); };
			gl.scissor = function(x, y, w, h) { const k = x + ',' + y + ',' + w + ',' + h; if (k === scissor) return skip(); scissor = k; counted.scissor(x, y, w, h); };
			gl.colorMask = function(r, g, b, a) { const k = '' + r + g + b + a; if (k === colorMask) return skip(); colorMask = k; counted.colorMask(r, g, b, a); };
			gl.depthMask = function(f) { if (f === depthMask) return skip(); depthMask = f; counted.depthMask(f); };
			gl.depthFunc = function(f) { if (f === depthFunc) return skip(); depthFunc = f; counted.depthFunc(f); };
			gl.blendFuncSeparate = function(a, b, c, d) { const k = a + ',' + b + ',' + c + ',' + d; if (k === blendFunc) return skip(); blendFunc = k; counted.blendFuncSeparate(a, b, c, d); };
			gl.blendFunc = function(a, b) { blendFunc = ''; counted.blendFunc(a, b); };
			gl.blendEquationSeparate = function(a, b) { const k = a + ',' + b; if (k === blendEquation) return skip(); blendEquation = k; counted.blendEquationSeparate(a, b); };
			gl.blendEquation = function(a) { blendEquation = ''; counted.blendEquation(a); };
			// Deleted objects leave the bindings (as GL does)
			gl.deleteTexture = function(t) { for (const [u, b] of boundTextures) if (b === t) boundTextures.set(u, null); counted.deleteTexture(t); };
			gl.deleteBuffer = function(b) {
				for (const [k, v] of boundBuffers) if (v === b) boundBuffers.set(k, null);
				for (const [k, v] of boundBases) if (v === b) boundBases.set(k, null);
				counted.deleteBuffer(b);
			};
			gl.deleteFramebuffer = function(f) {
				if (drawFramebuffer === f) drawFramebuffer = null;
				if (readFramebuffer === f) readFramebuffer = null;
				counted.deleteFramebuffer(f);
			};
			gl.deleteVertexArray = function(v) { if (vertexArray === v) vertexArray = null; counted.deleteVertexArray(v); };
			gl.deleteProgram = function(p) { if (program === p) program = null; counted.deleteProgram(p); };
			// Wrapped elsewhere in Emscripten's code paths: keep the cache right if anything
			// saves and restores bindings with getParameter
		});
		h.gsWeb->Pump();
		const double pumpMs = emscripten_get_now() - gsStart;
		h.gsMs += pumpMs;
		h.glMs += pumpMs;
		h.glMaxMs = std::max(h.glMaxMs, pumpMs);
		if(h.lastRaf != 0.0)
			h.rafMaxMs = std::max(h.rafMaxMs, time - h.lastRaf);
		h.lastRaf = time;
		h.rafs++;
		if(g_debug)
			DebugStats(h);
		if(h.statsStart == 0.0)
			h.statsStart = time; // rAF time is page-relative; emscripten_get_now() is absolute with pthreads
		if(time - h.statsStart >= 5000.0)
		{
			// Also where time goes on the GL thread (GPU-bound devices show it here)
			auto& gs = *h.gsWeb;
			std::printf("[webgs] %.1f game fps on screen (gl %.1f ms/frame, max %.0f ms, longest frame gap %.0f ms, fb copies %.0f/frame; "
			            "shaders %u in %.0f ms (%u precompiled), read-backs %u in %.0f ms, texture uploads %u (%u unchanged, skipped), hd loaded %u)\n",
			            h.frames * 1000.0 / (time - h.statsStart), h.rafs ? h.glMs / h.rafs : 0.0, h.glMaxMs, h.rafMaxMs,
			            h.frames ? static_cast<double>(gs.m_dstCopies) / h.frames : 0.0, gs.m_shaderCompiles, gs.m_shaderCompileMs, gs.m_shadersPrecompiled,
			            gs.m_framebufferWriteBacks, gs.m_writeBackMs, gs.m_textureUploads,
			            gs.m_textureUploadsSkipped, gs.m_hdTexturesLoaded - h.hdLoadedBefore);
			if(auto added = gs.TakeNewShaderCaps(); !added.empty())
			{
				// Remembered for the next session (precompiled then)
				std::string list;
				for(uint64_t caps : added)
				{
					char hex[20];
					std::snprintf(hex, sizeof(hex), "%s%016llx", list.empty() ? "" : ",", static_cast<unsigned long long>(caps));
					list += hex;
				}
				EM_ASM({
					const added = UTF8ToString($0).split(',');
					try
					{
						const open = indexedDB.open('ps2x', 1);
						open.onupgradeneeded = () => open.result.createObjectStore('kv');
						open.onsuccess = () => {
							const store = open.result.transaction('kv', 'readwrite').objectStore('kv');
							const get = store.get('shaders-v1');
							get.onsuccess = () => {
								const known = new Set((get.result || '').split(',').filter((c) => c.length == 16));
								for(const c of added) known.add(c);
								store.put([...known].slice(-1024).join(','), 'shaders-v1');
							};
						};
					}
					catch(e)
					{
					}
				}, list.c_str());
			}
			// VIF1/VU1 worker load: what it didn't spend waiting for the game's data or for the GL
			// thread (two frames queued); near 100% it holds the picture (and the game) back
			{
				const double windowMs = time - h.statsStart;
				std::printf("[webgs] VU1 worker %.0f%% busy (waited %.0f ms for data, %.0f ms for the GIF thread); "
				            "GIF thread %.0f%% busy (waited %.0f ms for work, %.0f ms for the GL thread)\n",
				            windowMs > 0.0 ? 100.0 * (1.0 - (h.idleMs + h.gifQueueWaitMs) / windowMs) : 0.0, h.idleMs, h.gifQueueWaitMs,
				            windowMs > 0.0 ? std::clamp(100.0 * (1.0 - (h.gifIdleMs + h.vblankWaitMs) / windowMs), 0.0, 100.0) : 0.0, h.gifIdleMs, h.vblankWaitMs);
				if(!g_debug)
					h.idleMs = h.vblankWaitMs = h.gifIdleMs = h.gifQueueWaitMs = 0.0;
			}
			{
				const auto& slow = gs.m_slowestFrameTimes;
				std::printf("[webgs] slowest frame %.0f ms on the GL thread: draw batches %.0f ms (largest %.0f), transfers %.0f ms, "
				            "flip %.0f ms (present %.0f)\n", slow.total, slow.batches, slow.largestBatch, slow.transfers, slow.flip, slow.present);
				gs.m_slowestFrameTimes = CGSHandler::FRAME_TIMES();
			}
			std::printf("[webgs] image transfers: %u swizzled in the VU1 worker; on the GL thread: %u format, %u alignment, %u range, %u interrupted\n",
			            gs.m_producerSwizzled, gs.m_producerDirect[0], gs.m_producerDirect[1], gs.m_producerDirect[2], gs.m_producerDirect[3]);
			gs.m_producerSwizzled = 0;
			for(uint32& count : gs.m_producerDirect)
				count = 0;
			gs.m_slowestBatchMs = 0.0;
			for(double& slowest : gs.m_slowestMs)
				slowest = 0.0;
			h.hdLoadedBefore = gs.m_hdTexturesLoaded;
			h.glMs = h.glMaxMs = h.rafMaxMs = 0.0;
			h.rafs = 0;
			gs.m_dstCopies = gs.m_shaderCompiles = gs.m_textureUploads = gs.m_textureUploadsSkipped = 0;
			gs.m_shaderCompileMs = gs.m_writeBackMs = gs.m_textureUploadMs = 0.0;
			if(!g_debug)
				gs.m_framebufferWriteBacks = 0;
			h.frames = 0;
			h.statsStart = time;
		}
		return h.ring->producerAlive ? EM_TRUE : EM_FALSE;
	}

	void RegisterJitFunctions();

	// DMAC/GIF/VIF1/VU1 for the worker thread: built there, because the VU1 JIT adds its code to
	// the function table of the thread that compiles it (each WebAssembly thread has its own).
	void SetupEmulation(Host* h)
	{
		h->dmac = std::make_unique<CDMAC>(h->ram, h->spr, h->vuMem0, h->vuMem1, h->ee);
		h->gif = std::make_unique<CGIF>(h->gs, *h->dmac, h->ram, h->spr);
		h->vpu1 = std::make_shared<CVpu>(1, CVpu::VPUINIT(h->microMem1, h->vuMem1, &h->vu1), *h->gif, h->intc, h->ram, h->spr);

		// VU1 context, as Play!'s EE subsystem sets it up.
		CMIPS& vu1 = h->vu1;
		vu1.m_executor = std::make_unique<CVuExecutor>(vu1, PS2::MICROMEM1SIZE);
		{
			// VU1 blocks jump straight to the next block (7 million blocks a second in a match, ~6
			// instructions each): with wasm tail calls where the browser has them (~18% less VU1
			// worker time on a Mac), otherwise handed to the dispatcher by the block that ended.
			// ?chain=0 turns chaining off, ?chain=dispatch forces the dispatcher hand-off.
			const int chainParam = g_vuChainParam; // read on the page thread (a worker's location is its script)
			const bool tailCalls = (chainParam == 1) && Jitter::CCodeGen_Wasm::HasTailCalls();
			if(chainParam != 0)
				static_cast<CVuExecutor*>(vu1.m_executor.get())->EnableBlockChaining(tailCalls);
			static_cast<CVuExecutor*>(vu1.m_executor.get())->EnableBlockStats(g_vuStats);
			CBasicBlock::s_keepCode = g_vuDump;
			// Superblocks: blocks that follow each other when a conditional branch isn't taken are
			// compiled into one function (~45% of block-to-block transitions in a match).
			CVuExecutor::s_superblocks = g_vuSuperblocks;
			// Flags nothing in micro memory reads aren't maintained (?vuflags=0 keeps them all)
			CVuExecutor::s_flagAnalysis = g_vuFlagAnalysis;
			// Flag reads after a value queued in the same block read its slot directly (?vuflagtrack=0: scan)
			VUShared::s_flagTracking = g_vuFlagTracking;
			// A micro memory image's blocks, once they stop changing, are merged into one wasm instance:
			// chained jumps no longer cross instances (~18 ns each in Chrome, ~43 ns in Firefox)
			CVuExecutor::s_moduleGroups = g_vuModuleGroups;
			// VU1 context fields stay in wasm locals for a whole compiled function (CodeGen
			// CacheContextInLocals) instead of being stored/reloaded around every block
			Jitter::CCodeGen_Wasm::s_cacheContextInLocals = g_vuContextLocals;
			std::printf("[webgs] VU1 superblocks %s\n", g_vuSuperblocks ? "on" : "off");
			std::printf("[webgs] VU1 block chaining %s\n", (chainParam == 0) ? "off" : tailCalls ? "with tail calls" : "through the dispatcher");
		}
		vu1.m_pMemoryMap->InsertReadMap(0x00000000, 0x00003FFF, h->vuMem1, 0x00);
		vu1.m_pMemoryMap->InsertReadMap(0x00008000, 0x00008FFF, [h](uint32 address, uint32) -> uint32 {
			if(address == CVpu::VU_ADDR_ITOP)
				return h->vpu1->GetVif().GetITOP();
			if(address == CVpu::VU_ADDR_TOP)
				return h->vpu1->GetVif().GetTOP();
			return 0xCCCCCCCC;
		}, 0x01);
		vu1.m_pMemoryMap->InsertWriteMap(0x00000000, 0x00003FFF, h->vuMem1, 0x00);
		vu1.m_pMemoryMap->InsertWriteMap(0x00008000, 0x00008FFF, [h](uint32 address, uint32 value) -> uint32 {
			if(address == CVpu::VU_ADDR_XGKICK)
			{
				h->xgkicks++;
				GifKick(*h, value);
			}
			return 0;
		}, 0x01);
		vu1.m_pMemoryMap->InsertInstructionMap(0x00000000, 0x00003FFF, h->microMem1, 0x01);
		vu1.m_pArch = &h->maVu1;
		vu1.m_pAddrTranslator = CMIPS::TranslateAddress64;
		vu1.m_vuMem = h->vuMem1;
		h->vuStateConnection = h->vpu1->VuStateChanged.Connect([h](CVpu::VU_STATE state) {
			if(state == CVpu::VU_STATE_RUNNING)
				h->vuStarts++;
		});
		h->vpu1->Reset();
	}

	// Worker thread: the live stream, VIF1, VU1 (its JIT code lives in this thread's function
	// table) and the GIF; everything for the GS goes to the page thread through Play!'s mailbox.
	void* HostThread(void* arg)
	{
		Host& h = *static_cast<Host*>(arg);
		RegisterJitFunctions();
		SetupEmulation(&h);
		h.gifSink = std::make_unique<GifSink>(h);
		h.gif->SetAsyncSink(h.gifSink.get());
		{
			pthread_t gifThread;
			pthread_create(&gifThread, nullptr, &GifThread, &h);
			pthread_detach(gifThread);
		}
		for(;;)
		{
			bool drew = false;
			for(int i = 0; i < 4 && ProcessPackets(h); i++)
				drew = true;
			if(!drew)
			{
				if(!h.ring->producerAlive && h.headerDone)
					break;
				const double sleepStart = emscripten_get_now();
				usleep(300); // the game writes a frame every ~16 ms
				h.idleMs += emscripten_get_now() - sleepStart;
			}
		}
		return nullptr;
	}

	void RegisterJitFunctions()
	{
		using Jitter::CWasmFunctionRegistry;
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&EmptyBlockHandler), "_EmptyBlockHandler", "vi");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_GetByteProxy), "_MemoryUtils_GetByteProxy", "iii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_GetHalfProxy), "_MemoryUtils_GetHalfProxy", "iii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_GetWordProxy), "_MemoryUtils_GetWordProxy", "iii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_GetDoubleProxy), "_MemoryUtils_GetDoubleProxy", "jii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_SetByteProxy), "_MemoryUtils_SetByteProxy", "viii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_SetHalfProxy), "_MemoryUtils_SetHalfProxy", "viii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_SetWordProxy), "_MemoryUtils_SetWordProxy", "viii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&MemoryUtils_SetDoubleProxy), "_MemoryUtils_SetDoubleProxy", "viji");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&LWL_Proxy), "_LWL_Proxy", "iiii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&LWR_Proxy), "_LWR_Proxy", "iiii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&LDL_Proxy), "_LDL_Proxy", "jiji");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&LDR_Proxy), "_LDR_Proxy", "jiji");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&SWL_Proxy), "_SWL_Proxy", "viii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&SWR_Proxy), "_SWR_Proxy", "viii");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&SDL_Proxy), "_SDL_Proxy", "viji");
		CWasmFunctionRegistry::RegisterFunction(reinterpret_cast<uintptr_t>(&SDR_Proxy), "_SDR_Proxy", "viji");
	}

	// Main thread: builds the GS/VIF1/VU1/GIF and starts the frame loop.
	// GL thread: owns the canvas (transferred as an OffscreenCanvas), the WebGL context and Play!'s
	// GS; draws in its own requestAnimationFrame loop.
	void* GlThread(void* arg)
	{
		auto* ring = static_cast<ps2live::RingHeader*>(arg);

		EmscriptenWebGLContextAttributes attr;
		emscripten_webgl_init_context_attributes(&attr);
		attr.majorVersion = 2;
		attr.minorVersion = 0;
		attr.alpha = EM_FALSE;
		attr.antialias = EM_FALSE;
		// Not preserved: the browser swaps instead of copying the whole picture every frame (a
		// heavy copy on phone GPUs). A frame with no flip draws nothing, so the last one stays.
		attr.preserveDrawingBuffer = EM_FALSE;
		attr.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
		attr.proxyContextToMainThread = EMSCRIPTEN_WEBGL_CONTEXT_PROXY_DISALLOW;
		g_context = emscripten_webgl_create_context("#canvas", &attr);
		if(g_context <= 0)
		{
			std::printf("[webgs] WebGL2 is not available (%d)\n", static_cast<int>(g_context));
			ring->consumerQuit = 1;
			return nullptr;
		}

		Host* h = new Host();
		h->ring = ring;
		h->ringData = ps2live::ringData(ring);
		h->ringCapacity = ring->capacity;
		h->ram = static_cast<uint8*>(std::aligned_alloc(16, PS2::EE_RAM_SIZE));
		h->spr = static_cast<uint8*>(std::aligned_alloc(16, PS2::EE_SPR_SIZE));
		h->vuMem0 = static_cast<uint8*>(std::aligned_alloc(16, PS2::VUMEM0SIZE));
		h->vuMem1 = static_cast<uint8*>(std::aligned_alloc(16, PS2::VUMEM1SIZE));
		h->microMem1 = new uint8[PS2::MICROMEM1SIZE];
		std::memset(h->ram, 0, PS2::EE_RAM_SIZE);
		std::memset(h->vuMem1, 0, PS2::VUMEM1SIZE);
		std::memset(h->microMem1, 0, PS2::MICROMEM1SIZE);

		CGSH_OpenGL::RegisterPreferences();
		CAppConfig::GetInstance().SetPreferenceInteger(PREF_CGSH_OPENGL_RESOLUTION_FACTOR, g_scale);
		std::printf("[webgs] internal resolution x%d\n", g_scale);

		h->gsWeb = new CGSH_Web(g_context);
		h->gsWeb->debug = g_debug;
		h->gs = h->gsWeb;
		h->gs->SetIntc(&h->intc);

		h->newFrameConnection = h->gs->OnNewFrame.Connect([h](uint32 drawCalls) {
			h->drawCalls += drawCalls;
			h->frames++; // a game frame finished on screen (runs on the page thread)
		});
		h->flipConnection = h->gs->OnFlipComplete.Connect([h]() { h->flips++; });
		h->gs->Initialize();
		h->gsWeb->Pump();
		UpdatePresentation(*h);
		h->gs->Reset();
		h->gsWeb->Pump();
		if(g_hd)
			h->gsWeb->EnableHdTextures("data/hd");
		h->gsWeb->SetHalfRateImage(g_halfRate);
		h->gsWeb->SetFsr(g_fsr);
		h->gsWeb->SetProducerSwizzle(true); // texture uploads swizzled in the VIF1/VU1 worker, not here
		{
			// Shaders built ahead of time: the game's known variants, then the ones this browser
			// met in earlier sessions (IndexedDB). With KHR_parallel_shader_compile the driver
			// builds them in the background; without it, one per frame.
			const bool parallel = EM_ASM_INT({ return GLctx.getExtension('KHR_parallel_shader_compile') ? 1 : 0; }) != 0;
			h->gsWeb->SetParallelShaderCompile(parallel);
			static const uint64_t knownShaders[] = {
#include "known_shaders.inc"
			    0};
			h->gsWeb->PrecompileShaders(knownShaders, std::size(knownShaders) - 1);
			std::printf("[webgs] %zu known shaders queued (parallel compile %s)\n", std::size(knownShaders) - 1, parallel ? "yes" : "no");
			EM_ASM({
				try
				{
					const open = indexedDB.open('ps2x', 1);
					open.onupgradeneeded = () => open.result.createObjectStore('kv');
					open.onsuccess = () => {
						const get = open.result.transaction('kv').objectStore('kv').get('shaders-v1');
						get.onsuccess = () => {
							if(get.result) _ps2xPrecompileShaderList(stringToNewUTF8(get.result));
						};
					};
				}
				catch(e)
				{
				}
			});
		}
		std::printf("[webgs] picture at %d fps\n", g_halfRate ? 30 : 60);

		ring->consumerAlive = 1;
		ring->consumerFlags = 1; // never waits on the data event: no wake-ups needed
		g_host = h;
		h->statsStart = 0.0;
		pthread_t thread;
		pthread_create(&thread, nullptr, &HostThread, h);
		pthread_detach(thread);
		std::printf("[webgs] GS host started (Play! GS on WebGL2 in its own thread, VIF1/VU1/GIF in another)\n");
		emscripten_request_animation_frame_loop(&OnAnimationFrame, nullptr);
		emscripten_exit_with_live_runtime(); // back to this worker's event loop, which runs the frames
		return nullptr;
	}

	// Page thread: only what needs the DOM: keyboard, gamepads and the canvas size.
	EM_BOOL OnPageFrame(double, void*)
	{
		double cssWidth = 0.0, cssHeight = 0.0;
		emscripten_get_element_css_size("#canvas", &cssWidth, &cssHeight);
		double ratio = emscripten_get_device_pixel_ratio();
		// Phones: at most 1080 device pixels on the short side. Their 3x screens made every
		// full-screen pass (FSR, clears, the browser's compositing) work on ~3 million pixels,
		// more than the eye gets from a PS2 picture there; the browser stretches the rest.
		static const bool phone = EM_ASM_INT({ return /Android|iPhone|iPad|Mobile/i.test(navigator.userAgent) ? 1 : 0; }) != 0;
		const double shortSide = std::min(cssWidth, cssHeight) * ratio;
		if(phone && shortSide > 1080.0)
			ratio *= 1080.0 / shortSide;
		g_wantedWidth.store(static_cast<uint32_t>(cssWidth * ratio + 0.5));
		g_wantedHeight.store(static_cast<uint32_t>(cssHeight * ratio + 0.5));
		PublishPad(g_ring);
		return g_ring->producerAlive ? EM_TRUE : EM_FALSE;
	}

	void StartOnMainThread(void* arg)
	{
		g_ring = static_cast<ps2live::RingHeader*>(arg);
		// Internal resolution: <page>?scale=N (1 = native PS2). Default 2, or 1 on phones, tablets
		// and machines with few cores, where the GPU has less room.
		g_scale = EM_ASM_INT({
			const small = /Android|iPhone|iPad|Mobile/i.test(navigator.userAgent) || (navigator.hardwareConcurrency || 8) <= 4;
			const fallback = small ? 1 : 2;
			const value = parseInt(new URLSearchParams(location.search).get('scale') || String(fallback), 10);
			return value >= 1 && value <= 4 ? value : fallback;
		});
		g_debug = EM_ASM_INT({ return new URLSearchParams(location.search).has('debug') ? 1 : 0; }) != 0;
		g_hd = EM_ASM_INT({ return new URLSearchParams(location.search).get('hd') === '0' ? 0 : 1; }) != 0;
		g_fsr = EM_ASM_INT({ return new URLSearchParams(location.search).get('fsr') === '0' ? 0 : 1; }) != 0;
		g_vuContextLocals = EM_ASM_INT({ return new URLSearchParams(location.search).get('vulocals') === '1' ? 1 : 0; }) != 0;
		g_vuModuleGroups = EM_ASM_INT({ return new URLSearchParams(location.search).get('vumodules') === '1' ? 1 : 0; }) != 0;
		g_vuFlagAnalysis = EM_ASM_INT({ return new URLSearchParams(location.search).get('vuflags') === '0' ? 0 : 1; }) != 0;
		g_vuFlagTracking = EM_ASM_INT({ return new URLSearchParams(location.search).get('vuflagtrack') === '0' ? 0 : 1; }) != 0;
		g_vuSuperblocks = EM_ASM_INT({ return new URLSearchParams(location.search).get('superblocks') === '0' ? 0 : 1; }) != 0;
		g_vuSlowPercent = EM_ASM_INT({ return parseInt(new URLSearchParams(location.search).get('vuslow') || '0', 10) || 0; });
		g_vuDump = EM_ASM_INT({ return new URLSearchParams(location.search).has('vudump') ? 1 : 0; }) != 0;
		g_vuStats = EM_ASM_INT({ return new URLSearchParams(location.search).has('vustats') ? 1 : 0; }) != 0;
		g_vuChainParam = EM_ASM_INT({
			const chain = new URLSearchParams(location.search).get('chain');
			return chain === '0' ? 0 : chain === 'dispatch' ? 2 : 1;
		});
		g_halfRate = EM_ASM_INT({
			const fps = new URLSearchParams(location.search).get('fps');
			return fps === '30' ? 1 : 0;
		}) != 0;
		OnPageFrame(0.0, nullptr); // first size, before the GL thread starts

		emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE, &OnKey);
		emscripten_set_keyup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE, &OnKey);
		emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, EM_TRUE, &OnBlur);
		emscripten_request_animation_frame_loop(&OnPageFrame, nullptr);

		pthread_attr_t attr;
		pthread_attr_init(&attr);
		emscripten_pthread_attr_settransferredcanvases(&attr, "#canvas");
		pthread_t thread;
		const int error = pthread_create(&thread, &attr, &GlThread, g_ring);
		pthread_attr_destroy(&attr);
		if(error != 0)
		{
			std::printf("[webgs] could not give the canvas to a thread (%d)\n", error);
			g_ring->consumerQuit = 1;
			return;
		}
		pthread_detach(thread);
	}
} // namespace

// Called by gs_dump_writer.cpp on the game's thread when PS2X_GS_LIVE=1.
bool ps2xWebStartGsHost(ps2live::RingHeader* header)
{
	emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, &StartOnMainThread, header);
	return true;
}

// ?vudump=1: [size (uint32)][blob] of the hottest VU1 blocks (see CGenericMipsExecutor::DumpHotBlocks)
extern "C" EMSCRIPTEN_KEEPALIVE uint8_t* ps2xVuDump()
{
	static std::vector<uint8_t> copy;
	std::lock_guard<std::mutex> lock(g_vuDumpMutex);
	const uint32_t size = static_cast<uint32_t>(g_vuDumpBlob.size());
	copy.resize(4 + size);
	std::memcpy(copy.data(), &size, 4);
	std::memcpy(copy.data() + 4, g_vuDumpBlob.data(), size);
	return copy.data();
}

extern "C" EMSCRIPTEN_KEEPALIVE void ps2xPrecompileShaderList(char* list)
{
	std::vector<uint64_t> caps;
	for(char* item = std::strtok(list, ","); item; item = std::strtok(nullptr, ","))
		caps.push_back(std::strtoull(item, nullptr, 16));
	std::free(list);
	if(g_host && !caps.empty())
	{
		g_host->gsWeb->PrecompileShaders(caps.data(), caps.size());
		std::printf("[webgs] %zu shaders from earlier sessions queued\n", caps.size());
	}
}
