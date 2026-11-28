/*
 * VitaCast - stream the PS Vita screen over Wi-Fi as MJPEG.
 *
 * How it works (one background thread):
 *   1. Wait a few seconds for the game to start, then make sure Wi-Fi/net is ready.
 *   2. Open a tiny web server on port 8080.
 *   3. When a viewer connects: grab the current screen, turn it into a JPEG with
 *      the Vita's hardware encoder, send it, repeat ~15 times per second.
 *
 * Watch it at:  http://<vita-ip>:8080   (browser or VLC)
 */

#include <stdarg.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/display.h>
#include <psp2/jpegenc.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <taihen.h>

/* ---------- settings you can tweak ---------- */
#define PORT          8080
#define TARGET_FPS    15     /* frames per second to send */
#define JPEG_RATIO    160    /* 0-255, higher = smaller file, lower quality */
#define MAX_W         960
#define MAX_H         544

#define ALIGN(x, a)   (((x) + ((a) - 1)) & ~((a) - 1))
#define LOG_PATH      "ux0:data/vitacast/log.txt"
#define BOUNDARY      "vitaframe"

static SceUID       g_thread = -1;
static volatile int g_running = 1;

/* encoder state */
static SceUID  g_ctx_block = -1, g_enc_block = -1;
static void   *g_ctx = NULL;      /* encoder context */
static void   *g_yuv = NULL;      /* converted picture */
static void   *g_jpeg = NULL;     /* finished jpeg */
static int     g_jpeg_max = 0;
static int     g_enc_w = 0, g_enc_h = 0;

/* ---------- small helpers ---------- */

static void log_msg(const char *fmt, ...) {
	char buf[256];
	va_list args;
	va_start(args, fmt);
	sceClibVsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);

	SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
	if (fd >= 0) {
		sceIoWrite(fd, buf, sceClibStrnlen(buf, sizeof(buf)));
		sceIoWrite(fd, "\n", 1);
		sceIoClose(fd);
	}
}

/* keep sending until everything is out (or the viewer disconnects) */
static int send_all(int sock, const void *data, int len) {
	const char *p = (const char *)data;
	while (len > 0) {
		int n = sceNetSend(sock, p, len, 0);
		if (n <= 0) return -1;
		p += n;
		len -= n;
	}
	return 0;
}

/* ---------- network setup ---------- */

static int net_setup(void) {
	sceSysmoduleLoadModule(SCE_SYSMODULE_NET);

	/* the game may already have networking running; only start it if not */
	if (sceNetShowNetstat() == SCE_NET_ERROR_ENOTINIT) {
		SceUID blk = sceKernelAllocMemBlock("vitacast_net", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x40000, NULL);
		if (blk < 0) { log_msg("net memory alloc failed 0x%08X", blk); return -1; }
		void *mem;
		sceKernelGetMemBlockBase(blk, &mem);

		SceNetInitParam p;
		p.memory = mem;
		p.size   = 0x40000;
		p.flags  = 0;
		int r = sceNetInit(&p);
		if (r < 0) { log_msg("sceNetInit failed 0x%08X", r); return -1; }
	}
	sceNetCtlInit(); /* ok if this "fails" because it's already running */

	/* wait for Wi-Fi to connect */
	while (g_running) {
		int state = 0;
		sceNetCtlInetGetState(&state);
		if (state == SCE_NETCTL_STATE_CONNECTED) break;
		sceKernelDelayThread(1000 * 1000);
	}

	SceNetCtlInfo info;
	if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info) >= 0)
		log_msg("Streaming at http://%s:%d", info.ip_address, PORT);
	return 0;
}

/* ---------- jpeg encoder ---------- */

static int encoder_alloc(void) {
	/* encoder context */
	int ctx_size = ALIGN(sceJpegEncoderGetContextSize(), 0x1000);
	g_ctx_block = sceKernelAllocMemBlock("vitacast_ctx", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, ctx_size, NULL);
	if (g_ctx_block < 0) { log_msg("ctx alloc failed 0x%08X", g_ctx_block); return -1; }
	sceKernelGetMemBlockBase(g_ctx_block, &g_ctx);

	/* picture buffers: hardware needs special "physically continuous" memory.
	   Try main memory first, then video memory (CDRAM) if the game used it up. */
	int yuv_size = ALIGN(MAX_W * MAX_H * 3 / 2, 0x100);
	g_jpeg_max   = MAX_W * MAX_H;
	int total    = yuv_size + g_jpeg_max;

	g_enc_block = sceKernelAllocMemBlock("vitacast_enc", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
	                                     ALIGN(total, 0x100000), NULL);
	if (g_enc_block < 0)
		g_enc_block = sceKernelAllocMemBlock("vitacast_enc", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
		                                     ALIGN(total, 0x40000), NULL);
	if (g_enc_block < 0) { log_msg("encoder buffer alloc failed 0x%08X", g_enc_block); return -1; }

	void *base;
	sceKernelGetMemBlockBase(g_enc_block, &base);
	g_yuv  = base;
	g_jpeg = (char *)base + yuv_size;
	return 0;
}

/* (re)start the encoder when the game's screen size changes */
static int encoder_setup(int w, int h) {
	if (w == g_enc_w && h == g_enc_h) return 0;
	if (g_enc_w) sceJpegEncoderEnd(g_ctx);

	int r = sceJpegEncoderInit(g_ctx, w, h,
	                           SCE_JPEGENC_PIXELFORMAT_YCBCR420 | SCE_JPEGENC_PIXELFORMAT_CSC_ARGB_YCBCR,
	                           g_jpeg, g_jpeg_max);
	if (r < 0) { log_msg("sceJpegEncoderInit(%dx%d) failed 0x%08X", w, h, r); g_enc_w = g_enc_h = 0; return -1; }
	sceJpegEncoderSetCompressionRatio(g_ctx, JPEG_RATIO);
	g_enc_w = w;
	g_enc_h = h;
	log_msg("encoder ready %dx%d", w, h);
	return 0;
}

/* grab the screen and encode it; returns jpeg size or <0 */
static int capture_frame(void) {
	SceDisplayFrameBuf fb;
	sceClibMemset(&fb, 0, sizeof(fb));
	fb.size = sizeof(fb);
	if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !fb.base)
		return -1;

	/* hardware wants sizes in multiples of 16 */
	int w = fb.width  & ~15;
	int h = fb.height & ~15;
	if (w <= 0 || h <= 0 || w > MAX_W || h > MAX_H) return -1;
	if (encoder_setup(w, h) < 0) return -1;

	sceJpegEncoderCsc(g_ctx, g_yuv, fb.base, fb.pitch, SCE_JPEGENC_PIXELFORMAT_ARGB8888);
	return sceJpegEncoderEncode(g_ctx, g_yuv);
}

/* ---------- streaming to one viewer ---------- */

static void serve_client(int client) {
	char req[512];
	sceNetRecv(client, req, sizeof(req), 0); /* we don't care what they asked for */

	const char *header =
		"HTTP/1.0 200 OK\r\n"
		"Content-Type: multipart/x-mixed-replace; boundary=" BOUNDARY "\r\n"
		"Cache-Control: no-cache\r\n"
		"Connection: close\r\n\r\n";
	if (send_all(client, header, sceClibStrnlen(header, 256)) < 0) return;

	const SceUInt64 frame_us = 1000000 / TARGET_FPS;

	while (g_running) {
		SceUInt64 start = sceKernelGetProcessTimeWide();

		int size = capture_frame();
		if (size > 0) {
			char part[128];
			int n = sceClibSnprintf(part, sizeof(part),
			                        "--" BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", size);
			if (send_all(client, part, n) < 0) break;
			if (send_all(client, g_jpeg, size) < 0) break;
			if (send_all(client, "\r\n", 2) < 0) break;
		}

		/* sleep the rest of this frame's time so we don't eat the game's CPU */
		SceUInt64 used = sceKernelGetProcessTimeWide() - start;
		sceKernelDelayThread(used < frame_us ? (SceUInt32)(frame_us - used) : 1000);
	}
}

static int stream_thread(SceSize args, void *argp) {
	sceKernelDelayThread(5 * 1000 * 1000); /* let the game finish booting */

	if (net_setup() < 0) return 0;
	if (encoder_alloc() < 0) return 0;

	int server = sceNetSocket("vitacast", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
	if (server < 0) { log_msg("socket failed 0x%08X", server); return 0; }

	SceNetSockaddrIn addr;
	sceClibMemset(&addr, 0, sizeof(addr));
	addr.sin_len         = sizeof(addr);
	addr.sin_family      = SCE_NET_AF_INET;
	addr.sin_port        = sceNetHtons(PORT);
	addr.sin_addr.s_addr = sceNetHtonl(SCE_NET_INADDR_ANY);

	if (sceNetBind(server, (SceNetSockaddr *)&addr, sizeof(addr)) < 0 || sceNetListen(server, 1) < 0) {
		log_msg("bind/listen failed");
		sceNetSocketClose(server);
		return 0;
	}

	while (g_running) {
		SceNetSockaddrIn caddr;
		unsigned int clen = sizeof(caddr);
		int client = sceNetAccept(server, (SceNetSockaddr *)&caddr, &clen);
		if (client < 0) { sceKernelDelayThread(500 * 1000); continue; }

		log_msg("viewer connected");
		serve_client(client);
		sceNetSocketClose(client);
		log_msg("viewer disconnected");
	}

	sceNetSocketClose(server);
	return 0;
}

/* ---------- plugin entry points ---------- */

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void *args) {
	sceIoMkdir("ux0:data/vitacast", 0777);

	/* low priority (191 = lowest normal user priority) so the game always comes first */
	g_thread = sceKernelCreateThread("vitacast_stream", stream_thread, 191, 0x4000, 0, 0, NULL);
	if (g_thread >= 0)
		sceKernelStartThread(g_thread, 0, NULL);
	return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
	g_running = 0;
	return SCE_KERNEL_STOP_SUCCESS;
}
