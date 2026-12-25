// Browser platform for the WebAssembly build, run at the start of main() (on a worker: the build
// uses PROXY_TO_PTHREAD, so the page's main thread stays free for the GS host).
//
// Files (WasmFS):
//   /game        fetch backend on <page>/data/: read on demand in 1 MB HTTP Range requests,
//                so the 4.7 GB ISO is never downloaded whole, only the sectors the game reads
//   /saves/mc0   OPFS (the browser's private file system): the memory card survives reloads;
//                the network configuration (BWNETCNF) comes from data/mc0/ the first time
// Environment: the GS host is the page (PS2X_GS_LIVE=1); online through the page's /net relay.
// Audio: the runtime's 48 kHz stereo stream goes into a ring buffer in the wasm memory, which an
// AudioWorklet on the page reads directly (the memory is a SharedArrayBuffer).

#include <emscripten.h>
#include <emscripten/wasmfs.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Opens a file the way the runtime will and reports what WasmFS answers (size, first bytes).
static void ProbeFile(const char* path)
{
	const int fd = open(path, O_RDONLY);
	if(fd < 0)
	{
		std::printf("[web] %s: open failed (%s)\n", path, std::strerror(errno));
		return;
	}
	const off_t size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	unsigned char head[4] = {};
	const ssize_t got = read(fd, head, sizeof(head));
	std::printf("[web] %s: size %lld, read %d -> %02x %02x %02x %02x\n", path, static_cast<long long>(size),
	            static_cast<int>(got), head[0], head[1], head[2], head[3]);
	close(fd);
}

// Copies a file from data/ onto the memory card unless it is there already.
static void SeedSaveFile(const char* from, const char* to)
{
	struct stat st;
	if(stat(to, &st) == 0)
		return;
	const int in = open(from, O_RDONLY);
	if(in < 0)
		return;
	const int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	char buffer[4096];
	ssize_t got;
	while(out >= 0 && (got = read(in, buffer, sizeof(buffer))) > 0)
		write(out, buffer, static_cast<size_t>(got));
	std::printf("[web] memory card: %s %s\n", to, out >= 0 ? "added" : "failed");
	if(out >= 0)
		close(out);
	close(in);
}

// web/disc_files.inc: the disc files the game opens through cdrom0: besides the raw ISO sectors
// (found with PS2X_VFS_LOG=1), served under data/iso/.
static const char* const kDiscFiles[] = {
#include "disc_files.inc"
};

void ps2xWasmPlatformInit(int& argc, char**& argv)
{
	backend_t data = wasmfs_create_fetch_backend("data", 1u << 20);
	int rc = wasmfs_create_directory("/game", 0777, data);
	std::printf("[web] mkdir /game -> %d\n", rc);
	rc = wasmfs_create_file("/game/NBAStreetV3.iso", 0444, data);
	std::printf("[web] create /game/NBAStreetV3.iso -> %d\n", rc);
	if(rc >= 0)
		close(rc);
	rc = mkdir("/game/iso", 0777); // a directory in the fetch backend: its files map to data/iso/
	std::printf("[web] mkdir /game/iso -> %d\n", rc);
	for(const char* name : kDiscFiles)
	{
		char path[256];
		std::snprintf(path, sizeof(path), "/game/iso/%s", name);
		rc = wasmfs_create_file(path, 0444, data);
		std::printf("[web] create %s -> %d\n", path, rc);
		if(rc >= 0)
			close(rc);
	}
	ProbeFile("/game/iso/SLUS_211.26");
	ProbeFile("/game/NBAStreetV3.iso");

	backend_t opfs = wasmfs_create_opfs_backend();
	wasmfs_create_directory("/saves", 0777, opfs);
	mkdir("/saves/mc0", 0777);
	// The network configuration the online menu asks for ("Your Network Configuration file").
	static const char* const kNetConfig[] = {"BWNETCNF", "dev000.dat", "ifc000.dat", "net000.cnf"};
	mkdir("/game/mc0", 0777);
	mkdir("/game/mc0/BWNETCNF", 0777);
	mkdir("/saves/mc0/BWNETCNF", 0777);
	for(const char* name : kNetConfig)
	{
		char from[96], to[96];
		std::snprintf(from, sizeof(from), "/game/mc0/BWNETCNF/%s", name);
		std::snprintf(to, sizeof(to), "/saves/mc0/BWNETCNF/%s", name);
		const int fd = wasmfs_create_file(from, 0444, data);
		if(fd >= 0)
			close(fd);
		SeedSaveFile(from, to);
	}

	setenv("PS2X_GS_LIVE", "1", 1);
	// The page reads keyboard and gamepads and publishes them in the live ring; the raylib pad
	// backend is headless here and would answer "no buttons" ahead of it.
	setenv("PS2X_NO_GAMEPAD", "1", 1);
	// <page>?nosleep: the game's wait loops spin instead of sleeping (comparisons)
	if(MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).has('nosleep') ? 1 : 0; }))
		setenv("PS2X_NO_IDLE_SLEEP", "1", 1);
	// <page>?debug: also what the game reads from the pad
	if(MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).has('debug') ? 1 : 0; }))
	{
		setenv("PS2X_PAD_LOG", "1", 1);
		setenv("PS2X_NET_LOG", "1", 1);
	}
	setenv("PS2X_MC_ROOT", "/saves/mc0", 1);
	// Online: the network adapter's traffic goes over a WebSocket to the page's server (/net),
	// whose relay reaches the game server. Each browser keeps its own id (a different MAC for
	// the server, which tells players apart by it).
	// <page>?online=0 (start screen setting): no network adapter
	if(MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).get('online') === '0' ? 1 : 0; }))
		setenv("PS2X_NET", "0", 1);
	else
		setenv("PS2X_NET", "1", 1);
	setenv("PS2X_NET_SERVER", "nbas3.xellrecomp.party", 1);
	char* netId = reinterpret_cast<char*>(MAIN_THREAD_EM_ASM_PTR({
		let id = null;
		try { id = localStorage.getItem('ps2x-net-id'); } catch (e) {}
		if (!id) {
			id = Array.from(crypto.getRandomValues(new Uint8Array(8)), (b) => b.toString(16).padStart(2, '0')).join('');
			try { localStorage.setItem('ps2x-net-id', id); } catch (e) {}
		}
		return stringToNewUTF8(id);
	}));
	setenv("PS2X_NET_ID", netId, 1);
	std::free(netId);
	setenv("PS2X_CD_IMAGE", "/game/NBAStreetV3.iso", 1);
	chdir("/game/iso");

	static char arg0[] = "ps2EntryRunner";
	static char arg1[] = "/game/iso/SLUS_211.26";
	static char* args[] = {arg0, arg1, nullptr};
	argc = 2;
	argv = args;
	std::printf("[web] files: /game -> data/ (on demand), saves: OPFS\n");
}

namespace
{
	// Single producer (the game thread) and single consumer (the AudioWorklet), counted in frames.
	constexpr uint32_t kAudioRingFrames = 32768; // ~680 ms
	alignas(16) int16_t g_audioRing[kAudioRingFrames * 2];
	alignas(8) std::atomic<uint32_t> g_audioIndex[2]; // [0] written, [1] read (by the worklet)
}

bool ps2xHostAudioInit()
{
	// The page owns the AudioContext (it may only start after a click or key press).
	MAIN_THREAD_ASYNC_EM_ASM(
	    {
		    if(typeof ps2xStartAudio == 'function')
			    ps2xStartAudio(HEAP16.buffer, $0, $1, $2);
	    },
	    g_audioRing, kAudioRingFrames, g_audioIndex);
	return true;
}

bool ps2xHostAudioWantsFrames(int)
{
	return true; // ps2xHostAudioWrite drops what doesn't fit
}

void ps2xHostAudioWrite(const int16_t* samples, int frames)
{
	uint32_t write = g_audioIndex[0].load(std::memory_order_relaxed);
	const uint32_t queued = write - g_audioIndex[1].load(std::memory_order_acquire);
	if(queued + static_cast<uint32_t>(frames) > kAudioRingFrames - 256)
		return; // the page isn't playing (no click yet) or fell far behind: drop
	for(int i = 0; i < frames; i++, write++)
	{
		const uint32_t slot = (write % kAudioRingFrames) * 2;
		g_audioRing[slot] = samples[i * 2];
		g_audioRing[slot + 1] = samples[i * 2 + 1];
	}
	g_audioIndex[0].store(write, std::memory_order_release);
}
