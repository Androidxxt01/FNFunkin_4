// PS4 audio backend:
// - Keeps decoder stubs only for formats not enabled in Build.xml (e.g. Opus,
//   or all decoders on minimal builds like ps4/flixel that do not set LIME_OGG
//   / LIME_DR_LIBS).
// - When LIME_OPENAL is defined, implements the OpenAL C API used by Lime's
//   OpenALBindings.cpp on top of a stereo 48 kHz S16 software mixer thread
//   feeding libSceAudioOut (with lock-free mixing, OOM/noexcept safety, smooth
//   gain ramp, cubic Hermite resampling, soft limiting, and silent virtual-clock
//   fallback if hardware output cannot be opened).
#include <media/decoders/FlacDecoder.h>
#include <media/decoders/MP3Decoder.h>
#include <media/decoders/OggDecoder.h>
#include <media/decoders/OpusDecoder.h>
#include <media/decoders/WavDecoder.h>

namespace lime
{

#define PS4_DECODER(NAME) \
	NAME##Decoder::~NAME##Decoder() {} \
	bool NAME##Decoder::Open(Resource *) { return false; } \
	size_t NAME##Decoder::Decode(void *, size_t, AudioFormat) { return 0; } \
	bool NAME##Decoder::Rewind() { return false; } \
	bool NAME##Decoder::Seek(int64_t) { return false; } \
	bool NAME##Decoder::CanSeek() { return false; } \
	int64_t NAME##Decoder::Tell() { return 0; } \
	int64_t NAME##Decoder::Total() { return 0; }

#ifndef LIME_OGG
	PS4_DECODER(Ogg)
#endif
#ifndef LIME_OPUS
	PS4_DECODER(Opus)
#endif
#ifndef LIME_DR_LIBS
	PS4_DECODER(Flac)
	PS4_DECODER(MP3)
	PS4_DECODER(Wav)
#endif

} // namespace lime

#ifdef LIME_OPENAL

#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <pthread.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <orbis/AudioOut.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

#include "AL/al.h"
#include "AL/alc.h"
#include "AL/alext.h"
#include "AL/efx.h"

struct ALCdevice
{
	int unused;
};

struct ALCcontext
{
	ALCdevice *device;
};

namespace
{

constexpr int kOutSampleRate = 48000;
constexpr size_t kOutFrames = 512; // ~10.67 ms per period (multiple of 256 for SceAudioOut)
constexpr double kMaxInterpUs = ((double)kOutFrames * 1000000.0) / (double)kOutSampleRate;
constexpr size_t kGainRampFrames = 64; // ~1.33 ms anti-click ramp
constexpr uint64_t kPortRetryIntervalUs = 2000000; // 2 s
constexpr int kMaxConsecutiveOutErrors = 5;
constexpr float kMaxPitch = 32.0f;
constexpr float kMaxGain = 16.0f;
constexpr int kMixerPriority = ORBIS_KERNEL_PRIO_FIFO_HIGHEST + 128; // 384 (above normal 700)
constexpr float kHalfPi = 1.5707963267948966f;

struct PS4ALBuffer
{
	int16_t *samples = nullptr;
	size_t sampleCount = 0;
	int channels = 0;
	int sampleRate = kOutSampleRate;
	size_t frameCount = 0;

	PS4ALBuffer() = default;
	~PS4ALBuffer() { free(samples); }
	PS4ALBuffer(const PS4ALBuffer &) = delete;
	PS4ALBuffer &operator=(const PS4ALBuffer &) = delete;
};

struct QueuedEntry
{
	ALuint id = 0;
	std::shared_ptr<PS4ALBuffer> buf;
};

struct PS4ALSource
{
	ALint state = AL_INITIAL;
	ALuint bufferId = 0;
	std::shared_ptr<PS4ALBuffer> boundBuffer;
	std::vector<QueuedEntry> queue;
	size_t queueProcessed = 0;
	double samplePos = 0.0;
	float gain = 1.0f;
	float pitch = 1.0f;
	float pos[3] = {0.0f, 0.0f, 0.0f};
	bool looping = false;
	uint64_t lastMixTimeUs = 0;
	uint32_t generation = 0;
	float prevGainL = 0.0f;
	float prevGainR = 0.0f;
	bool seekedWhileStopped = false;
	mutable double lastReportedSec = 0.0;
};

struct MixItem
{
	ALuint id = 0;
	uint32_t generation = 0;
	double samplePos = 0.0;
	double pitch = 1.0;
	float gainL = 0.0f;
	float gainR = 0.0f;
	float prevGainL = 0.0f;
	float prevGainR = 0.0f;
	bool looping = false;
	bool hasQueue = false;
	size_t baseQueueIdx = 0;
	size_t queueProcessed = 0;
	size_t totalQueueSize = 0;
	bool stopped = false;
	bool wrappedLoop = false;
	std::vector<std::shared_ptr<PS4ALBuffer>> bufs;
};

pthread_once_t g_mutexOnce = PTHREAD_ONCE_INIT;
pthread_mutex_t g_audioMutex;
bool g_mutexReady = false;

std::unordered_map<ALuint, std::shared_ptr<PS4ALBuffer>> g_buffers;
std::unordered_map<ALuint, PS4ALSource> g_sources;

ALuint g_nextBufferId = 1;
ALuint g_nextSourceId = 1;
ALuint g_nextDummyId = 1;
float g_listenerGain = 1.0f;

std::atomic<ALenum> g_alError{AL_NO_ERROR};
std::atomic<ALCenum> g_alcError{ALC_NO_ERROR};

std::atomic<int32_t> g_portHandle{-1};
std::atomic<bool> g_threadStarted{false};
std::atomic<bool> g_portWedged{false};
std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{false};
std::atomic<bool> g_audioOutInited{false};
pthread_t g_audioThread;

ALCdevice *g_device = nullptr;
ALCcontext *g_context = nullptr;
ALCcontext *g_currentContext = nullptr;

void ps4AudioLog(const char *fmt, ...)
{
	char buf[384];
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	if (n > 0)
	{
		sceKernelDebugOutText(0, buf);
	}
}

inline void setAlError(ALenum err) noexcept
{
	if (err == AL_NO_ERROR) return;
	ALenum expected = AL_NO_ERROR;
	g_alError.compare_exchange_strong(expected, err, std::memory_order_acq_rel);
}

inline void setAlcError(ALCenum err) noexcept
{
	if (err == ALC_NO_ERROR) return;
	ALCenum expected = ALC_NO_ERROR;
	g_alcError.compare_exchange_strong(expected, err, std::memory_order_acq_rel);
}

void initAudioMutexOnce()
{
	if (pthread_mutex_init(&g_audioMutex, nullptr) == 0)
	{
		g_mutexReady = true;
	}
	else
	{
		ps4AudioLog("[lime-ps4] FATAL: pthread_mutex_init failed\n");
	}
}

bool ensureAudioMutex() noexcept
{
	pthread_once(&g_mutexOnce, initAudioMutexOnce);
	return g_mutexReady;
}

void lockAudio() noexcept
{
	ensureAudioMutex();
	if (g_mutexReady)
	{
		pthread_mutex_lock(&g_audioMutex);
	}
}

void unlockAudio() noexcept
{
	if (g_mutexReady)
	{
		pthread_mutex_unlock(&g_audioMutex);
	}
}

struct AudioLockGuard
{
	AudioLockGuard() noexcept { lockAudio(); }
	~AudioLockGuard() noexcept { unlockAudio(); }
	AudioLockGuard(const AudioLockGuard &) = delete;
	AudioLockGuard &operator=(const AudioLockGuard &) = delete;
};

int32_t openAudioOutPort() noexcept
{
	if (!g_audioOutInited.load(std::memory_order_acquire))
	{
		int32_t initRc = sceAudioOutInit();
		ps4AudioLog("[lime-ps4] sceAudioOutInit -> 0x%08x\n", (uint32_t)initRc);
		// 0x80260006 == SCE_AUDIO_OUT_ERROR_ALREADY_INIT
		if (initRc == 0 || (uint32_t)initRc == 0x80260006u)
		{
			g_audioOutInited.store(true, std::memory_order_release);
		}
	}

	int32_t handle = sceAudioOutOpen(
		ORBIS_USER_SERVICE_USER_ID_SYSTEM,
		ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
		0,
		(uint32_t)kOutFrames,
		(uint32_t)kOutSampleRate,
		ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);

	if (handle <= 0)
	{
		int32_t sysRc = handle;
		OrbisUserServiceUserId uid = -1;
		int32_t uidRc = sceUserServiceGetInitialUser(&uid);
		if (uidRc == 0 && uid >= 0)
		{
			handle = sceAudioOutOpen(
				uid,
				ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
				0,
				(uint32_t)kOutFrames,
				(uint32_t)kOutSampleRate,
				ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
		}
		ps4AudioLog("[lime-ps4] sceAudioOutOpen system=0x%08x uid=%d(0x%08x) -> handle=%d\n",
		            (uint32_t)sysRc, (int)uid, (uint32_t)uidRc, (int)handle);
	}
	else
	{
		ps4AudioLog("[lime-ps4] sceAudioOutOpen -> handle=%d (48kHz S16 stereo, %u frames)\n",
		            (int)handle, (unsigned)kOutFrames);
	}

	return handle;
}

inline int16_t floatToS16(float s) noexcept
{
	if (!std::isfinite(s)) return 0;
	if (s > 1.0f) s = 1.0f;
	else if (s < -1.0f) s = -1.0f;
	long v = lrintf(s * 32767.0f);
	if (v > 32767) v = 32767;
	else if (v < -32768) v = -32768;
	return (int16_t)v;
}

inline int16_t softClipToS16(float v) noexcept
{
	if (!std::isfinite(v)) return 0;
	constexpr float kThresh = 0.85f;
	constexpr float kHead = 0.15f;
	float av = fabsf(v);
	if (av > kThresh)
	{
		float shaped = kThresh + kHead * tanhf((av - kThresh) / kHead);
		v = v < 0.0f ? -shaped : shaped;
	}
	if (v > 1.0f) v = 1.0f;
	else if (v < -1.0f) v = -1.0f;
	long s = lrintf(v * 32767.0f);
	if (s > 32767) s = 32767;
	else if (s < -32768) s = -32768;
	return (int16_t)s;
}

inline float hermite4(float y0, float y1, float y2, float y3, float t) noexcept
{
	float c0 = y1;
	float c1 = 0.5f * (y2 - y0);
	float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
	float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
	return ((c3 * t + c2) * t + c1) * t + c0;
}

inline float fetchSample(const PS4ALBuffer *buf, const PS4ALBuffer *nextBuf,
                         int64_t frameIdx, int ch, bool loopingSingle) noexcept
{
	const int64_t fc = (int64_t)buf->frameCount;
	if (frameIdx < 0)
	{
		if (loopingSingle && fc > 0)
		{
			frameIdx = ((frameIdx % fc) + fc) % fc;
		}
		else
		{
			frameIdx = 0;
		}
	}
	else if (frameIdx >= fc)
	{
		if (loopingSingle && fc > 0)
		{
			frameIdx %= fc;
		}
		else if (nextBuf && nextBuf->samples && nextBuf->frameCount > 0 && nextBuf->channels == buf->channels)
		{
			int64_t ni = frameIdx - fc;
			const int64_t nfc = (int64_t)nextBuf->frameCount;
			if (ni >= nfc) ni = nfc - 1;
			return (float)nextBuf->samples[(size_t)ni * (size_t)nextBuf->channels + (size_t)ch] * (1.0f / 32768.0f);
		}
		else
		{
			frameIdx = fc - 1;
		}
	}
	return (float)buf->samples[(size_t)frameIdx * (size_t)buf->channels + (size_t)ch] * (1.0f / 32768.0f);
}

inline bool isBufferPlayable(const std::shared_ptr<PS4ALBuffer> &buf) noexcept
{
	return buf && buf->samples && buf->frameCount > 0 && buf->sampleRate > 0 &&
	       (buf->channels == 1 || buf->channels == 2);
}

std::shared_ptr<PS4ALBuffer> getActiveBufferLocked(const PS4ALSource &src) noexcept
{
	if (src.queue.empty())
	{
		return src.boundBuffer;
	}
	if (src.queueProcessed < src.queue.size())
	{
		return src.queue[src.queueProcessed].buf;
	}
	return nullptr;
}

bool sourceHasPlayableBufferLocked(const PS4ALSource &src) noexcept
{
	return isBufferPlayable(getActiveBufferLocked(src));
}

double getSourceInterpFramesLocked(const PS4ALSource &src, const std::shared_ptr<PS4ALBuffer> &buf, bool allowInterp) noexcept
{
	double frames = src.samplePos;
	if (!std::isfinite(frames)) frames = 0.0;
	if (allowInterp && g_threadStarted.load(std::memory_order_acquire) &&
	    !g_paused.load(std::memory_order_acquire) && src.state == AL_PLAYING && src.lastMixTimeUs != 0)
	{
		uint64_t nowUs = sceKernelGetProcessTime();
		if (nowUs > src.lastMixTimeUs)
		{
			double dtUs = (double)(nowUs - src.lastMixTimeUs);
			if (dtUs > kMaxInterpUs) dtUs = kMaxInterpUs;
			double p = (std::isfinite(src.pitch) && src.pitch > 0.001f) ? (double)src.pitch : 1.0;
			frames += (dtUs / 1000000.0) * (double)buf->sampleRate * p;
		}
	}
	if (frames < 0.0) frames = 0.0;
	if (frames > (double)buf->frameCount) frames = (double)buf->frameCount;
	return frames;
}

double getSourceSecOffsetLocked(const PS4ALSource &src, bool allowInterp) noexcept
{
	double sec = 0.0;
	if (src.queue.empty())
	{
		const auto &buf = src.boundBuffer;
		if (!buf || buf->sampleRate <= 0) return 0.0;
		double frames = getSourceInterpFramesLocked(src, buf, allowInterp);
		sec = frames / (double)buf->sampleRate;
	}
	else
	{
		for (size_t i = 0; i < src.queueProcessed && i < src.queue.size(); i++)
		{
			const auto &b = src.queue[i].buf;
			if (b && b->sampleRate > 0)
			{
				sec += (double)b->frameCount / (double)b->sampleRate;
			}
		}
		auto cur = getActiveBufferLocked(src);
		if (cur && cur->sampleRate > 0)
		{
			double frames = getSourceInterpFramesLocked(src, cur, allowInterp);
			sec += frames / (double)cur->sampleRate;
		}
	}

	if (allowInterp && src.state == AL_PLAYING)
	{
		if (sec < src.lastReportedSec)
		{
			sec = src.lastReportedSec;
		}
		else
		{
			src.lastReportedSec = sec;
		}
	}
	return sec;
}

double getSourceFrameOffsetLocked(const PS4ALSource &src, bool allowInterp) noexcept
{
	if (src.queue.empty())
	{
		const auto &buf = src.boundBuffer;
		if (!buf || buf->sampleRate <= 0) return 0.0;
		return getSourceInterpFramesLocked(src, buf, allowInterp);
	}

	double total = 0.0;
	for (size_t i = 0; i < src.queueProcessed && i < src.queue.size(); i++)
	{
		const auto &b = src.queue[i].buf;
		if (b) total += (double)b->frameCount;
	}
	auto cur = getActiveBufferLocked(src);
	if (cur && cur->sampleRate > 0)
	{
		total += getSourceInterpFramesLocked(src, cur, allowInterp);
	}
	return total;
}

void setSourceSecOffsetLocked(PS4ALSource &src, double sec) noexcept
{
	if (!std::isfinite(sec) || sec < 0.0) sec = 0.0;
	double appliedSec = 0.0;

	if (src.queue.empty())
	{
		const auto &buf = src.boundBuffer;
		if (buf && buf->sampleRate > 0)
		{
			double dur = (double)buf->frameCount / (double)buf->sampleRate;
			if (sec > dur) sec = dur;
			src.samplePos = sec * (double)buf->sampleRate;
			appliedSec = sec;
		}
		else
		{
			src.samplePos = 0.0;
			appliedSec = 0.0;
		}
	}
	else
	{
		double remaining = sec;
		size_t idx = 0;
		bool placed = false;
		while (idx < src.queue.size())
		{
			const auto &b = src.queue[idx].buf;
			if (!b || b->sampleRate <= 0)
			{
				idx++;
				continue;
			}
			double dur = (double)b->frameCount / (double)b->sampleRate;
			if (remaining < dur)
			{
				src.queueProcessed = idx;
				src.samplePos = remaining * (double)b->sampleRate;
				appliedSec += remaining;
				placed = true;
				break;
			}
			remaining -= dur;
			appliedSec += dur;
			idx++;
		}
		if (!placed)
		{
			src.queueProcessed = src.queue.size();
			src.samplePos = 0.0;
		}
	}

	src.lastReportedSec = appliedSec;
	src.lastMixTimeUs = sceKernelGetProcessTime();
	src.generation++;
	if (src.state == AL_STOPPED)
	{
		src.seekedWhileStopped = true;
	}
}

void setSourceFrameOffsetLocked(PS4ALSource &src, double frames) noexcept
{
	if (!std::isfinite(frames) || frames < 0.0) frames = 0.0;
	double appliedSec = 0.0;

	if (src.queue.empty())
	{
		const auto &buf = src.boundBuffer;
		if (buf && buf->sampleRate > 0)
		{
			if (frames > (double)buf->frameCount) frames = (double)buf->frameCount;
			src.samplePos = frames;
			appliedSec = frames / (double)buf->sampleRate;
		}
		else
		{
			src.samplePos = 0.0;
		}
	}
	else
	{
		double remaining = frames;
		size_t idx = 0;
		bool placed = false;
		while (idx < src.queue.size())
		{
			const auto &b = src.queue[idx].buf;
			if (!b || b->sampleRate <= 0)
			{
				idx++;
				continue;
			}
			double fc = (double)b->frameCount;
			if (remaining < fc)
			{
				src.queueProcessed = idx;
				src.samplePos = remaining;
				appliedSec += remaining / (double)b->sampleRate;
				placed = true;
				break;
			}
			remaining -= fc;
			appliedSec += fc / (double)b->sampleRate;
			idx++;
		}
		if (!placed)
		{
			src.queueProcessed = src.queue.size();
			src.samplePos = 0.0;
		}
	}

	src.lastReportedSec = appliedSec;
	src.lastMixTimeUs = sceKernelGetProcessTime();
	src.generation++;
	if (src.state == AL_STOPPED)
	{
		src.seekedWhileStopped = true;
	}
}

void clearMixItemBuffers(std::vector<MixItem> &items) noexcept
{
	for (auto &item : items)
	{
		item.bufs.clear();
	}
	items.clear();
}

void *audioMixThread(void *) noexcept
{
	int32_t prioRc = scePthreadSetprio(scePthreadSelf(), kMixerPriority);
	ps4AudioLog("[lime-ps4] audio mixer priority(%d) -> 0x%08x\n", kMixerPriority, (uint32_t)prioRc);

	int16_t outBuf[2][kOutFrames * 2];
	float mixBuf[kOutFrames * 2];
	int bufIdx = 0;
	int consecutiveErrors = 0;
	uint64_t lastRetryUs = sceKernelGetProcessTime();
	bool loggedOutError = false;

	std::vector<MixItem> items;
	try
	{
		items.reserve(32);
	}
	catch (...)
	{
	}

	while (g_running.load(std::memory_order_acquire))
	{
		try
		{
			if (g_paused.load(std::memory_order_acquire))
			{
				sceKernelUsleep(10000);
				continue;
			}

			int32_t port = g_portHandle.load(std::memory_order_acquire);
			if (port <= 0)
			{
				uint64_t nowUs = sceKernelGetProcessTime();
				if (nowUs >= lastRetryUs && (nowUs - lastRetryUs) >= kPortRetryIntervalUs)
				{
					lastRetryUs = nowUs;
					int32_t newPort = openAudioOutPort();
					if (newPort > 0)
					{
						g_portHandle.store(newPort, std::memory_order_release);
						g_portWedged.store(false, std::memory_order_release);
						port = newPort;
						consecutiveErrors = 0;
						loggedOutError = false;
						ps4AudioLog("[lime-ps4] audio output port recovered (handle=%d)\n", (int)newPort);
					}
				}
			}

			clearMixItemBuffers(items);

			// 1. Snapshot active playing sources under the lock (microseconds).
			{
				AudioLockGuard guard;
				const float masterGain = std::isfinite(g_listenerGain) && g_listenerGain >= 0.0f
					? (g_listenerGain > kMaxGain ? kMaxGain : g_listenerGain)
					: 0.0f;

				for (auto &kv : g_sources)
				{
					PS4ALSource &src = kv.second;
					if (src.state != AL_PLAYING) continue;

					MixItem item;
					item.id = kv.first;
					item.generation = src.generation;
					item.samplePos = (std::isfinite(src.samplePos) && src.samplePos >= 0.0) ? src.samplePos : 0.0;
					item.pitch = (std::isfinite(src.pitch) && src.pitch > 0.001f)
						? (double)(src.pitch > kMaxPitch ? kMaxPitch : src.pitch)
						: 1.0;

					float srcGain = (std::isfinite(src.gain) && src.gain >= 0.0f)
						? (src.gain > kMaxGain ? kMaxGain : src.gain)
						: 0.0f;
					float totalGain = srcGain * masterGain;
					float pan = std::isfinite(src.pos[0]) ? src.pos[0] : 0.0f;
					if (pan < -1.0f) pan = -1.0f;
					else if (pan > 1.0f) pan = 1.0f;
					item.gainL = totalGain * (pan > 0.0f ? cosf(pan * kHalfPi) : 1.0f);
					item.gainR = totalGain * (pan < 0.0f ? cosf((-pan) * kHalfPi) : 1.0f);
					item.prevGainL = std::isfinite(src.prevGainL) ? src.prevGainL : item.gainL;
					item.prevGainR = std::isfinite(src.prevGainR) ? src.prevGainR : item.gainR;
					item.looping = src.looping;
					item.hasQueue = !src.queue.empty();
					item.baseQueueIdx = src.queueProcessed;
					item.queueProcessed = src.queueProcessed;
					item.totalQueueSize = src.queue.size();

					if (!item.hasQueue)
					{
						if (isBufferPlayable(src.boundBuffer))
						{
							item.bufs.push_back(src.boundBuffer);
						}
						else
						{
							src.state = AL_STOPPED;
							src.lastReportedSec = 0.0;
							src.prevGainL = 0.0f;
							src.prevGainR = 0.0f;
							continue;
						}
					}
					else
					{
						if (src.queueProcessed >= src.queue.size())
						{
							src.state = AL_STOPPED;
							src.samplePos = 0.0;
							src.lastReportedSec = 0.0;
							src.prevGainL = 0.0f;
							src.prevGainR = 0.0f;
							continue;
						}
						for (size_t qi = src.queueProcessed; qi < src.queue.size(); qi++)
						{
							item.bufs.push_back(src.queue[qi].buf);
						}
					}

					items.push_back(std::move(item));
				}
			}

			// 2. Mix completely lock-free (or advance virtual clock if port <= 0).
			const bool hasAudioOut = (port > 0);
			if (hasAudioOut)
			{
				memset(mixBuf, 0, sizeof(mixBuf));
			}

			for (auto &item : items)
			{
				size_t relIdx = 0;
				if (relIdx >= item.bufs.size() || !isBufferPlayable(item.bufs[relIdx]))
				{
					item.stopped = true;
					continue;
				}

				const PS4ALBuffer *buf = item.bufs[relIdx].get();
				double step = ((double)buf->sampleRate / (double)kOutSampleRate) * item.pitch;
				const bool doRamp = hasAudioOut &&
					(fabsf(item.gainL - item.prevGainL) > 1e-5f || fabsf(item.gainR - item.prevGainR) > 1e-5f);
				const bool isSingleLoop = item.looping && !item.hasQueue;

				for (size_t i = 0; i < kOutFrames; i++)
				{
					while (item.samplePos >= (double)buf->frameCount)
					{
						if (!item.hasQueue)
						{
							if (item.looping)
							{
								item.samplePos = fmod(item.samplePos, (double)buf->frameCount);
								if (!std::isfinite(item.samplePos) || item.samplePos < 0.0) item.samplePos = 0.0;
								item.wrappedLoop = true;
								break;
							}
							else
							{
								item.samplePos = (double)buf->frameCount;
								item.stopped = true;
								buf = nullptr;
								break;
							}
						}
						else
						{
							item.samplePos -= (double)buf->frameCount;
							item.queueProcessed++;
							relIdx++;
							if (relIdx >= item.bufs.size())
							{
								item.samplePos = 0.0;
								item.stopped = true;
								buf = nullptr;
								break;
							}
							if (!isBufferPlayable(item.bufs[relIdx]))
							{
								item.samplePos = 0.0;
								item.stopped = true;
								buf = nullptr;
								break;
							}
							buf = item.bufs[relIdx].get();
							step = ((double)buf->sampleRate / (double)kOutSampleRate) * item.pitch;
						}
					}
					if (!buf) break;

					if (hasAudioOut)
					{
						float gL = item.gainL;
						float gR = item.gainR;
						if (doRamp && i < kGainRampFrames)
						{
							const float a = (float)(i + 1) / (float)kGainRampFrames;
							gL = item.prevGainL + (item.gainL - item.prevGainL) * a;
							gR = item.prevGainR + (item.gainR - item.prevGainR) * a;
						}

						const double pos = item.samplePos;
						const double posFloor = floor(pos);
						const bool exactPath = (buf->sampleRate == kOutSampleRate && item.pitch == 1.0 && pos == posFloor);

						float l = 0.0f;
						float r = 0.0f;

						if (exactPath)
						{
							size_t idx = (size_t)posFloor;
							if (idx >= buf->frameCount) idx = buf->frameCount - 1;
							if (buf->channels == 1)
							{
								float s = (float)buf->samples[idx] * (1.0f / 32768.0f);
								l = s;
								r = s;
							}
							else
							{
								l = (float)buf->samples[idx * 2] * (1.0f / 32768.0f);
								r = (float)buf->samples[idx * 2 + 1] * (1.0f / 32768.0f);
							}
						}
						else
						{
							int64_t idx = (int64_t)posFloor;
							if (idx < 0) idx = 0;
							if (idx >= (int64_t)buf->frameCount) idx = (int64_t)buf->frameCount - 1;
							const float frac = (float)(pos - posFloor);
							const PS4ALBuffer *nextBuf = nullptr;
							if (item.hasQueue && (relIdx + 1) < item.bufs.size() && isBufferPlayable(item.bufs[relIdx + 1]))
							{
								nextBuf = item.bufs[relIdx + 1].get();
							}

							if (buf->channels == 1)
							{
								float y0 = fetchSample(buf, nextBuf, idx - 1, 0, isSingleLoop);
								float y1 = fetchSample(buf, nextBuf, idx, 0, isSingleLoop);
								float y2 = fetchSample(buf, nextBuf, idx + 1, 0, isSingleLoop);
								float y3 = fetchSample(buf, nextBuf, idx + 2, 0, isSingleLoop);
								float s = hermite4(y0, y1, y2, y3, frac);
								l = s;
								r = s;
							}
							else
							{
								float l0 = fetchSample(buf, nextBuf, idx - 1, 0, isSingleLoop);
								float l1 = fetchSample(buf, nextBuf, idx, 0, isSingleLoop);
								float l2 = fetchSample(buf, nextBuf, idx + 1, 0, isSingleLoop);
								float l3 = fetchSample(buf, nextBuf, idx + 2, 0, isSingleLoop);
								float r0 = fetchSample(buf, nextBuf, idx - 1, 1, isSingleLoop);
								float r1 = fetchSample(buf, nextBuf, idx, 1, isSingleLoop);
								float r2 = fetchSample(buf, nextBuf, idx + 1, 1, isSingleLoop);
								float r3 = fetchSample(buf, nextBuf, idx + 2, 1, isSingleLoop);
								l = hermite4(l0, l1, l2, l3, frac);
								r = hermite4(r0, r1, r2, r3, frac);
							}
						}

						mixBuf[i * 2] += l * gL;
						mixBuf[i * 2 + 1] += r * gR;
					}

					item.samplePos += step;
				}
			}

			// 3. Output lock-free (or pace virtual clock when port <= 0).
			if (hasAudioOut)
			{
				int16_t *out = outBuf[bufIdx];
				for (size_t j = 0; j < kOutFrames * 2; j++)
				{
					out[j] = softClipToS16(mixBuf[j]);
				}

				int32_t outRc = sceAudioOutOutput(port, out);
				if (outRc < 0)
				{
					consecutiveErrors++;
					if (!loggedOutError || consecutiveErrors == kMaxConsecutiveOutErrors)
					{
						loggedOutError = true;
						ps4AudioLog("[lime-ps4] sceAudioOutOutput failed: 0x%08x (count=%d)\n",
						            (uint32_t)outRc, consecutiveErrors);
					}
					if (consecutiveErrors >= kMaxConsecutiveOutErrors)
					{
						sceAudioOutClose(port);
						g_portHandle.store(-1, std::memory_order_release);
						g_portWedged.store(true, std::memory_order_release);
						consecutiveErrors = 0;
						lastRetryUs = sceKernelGetProcessTime();
					}
					clearMixItemBuffers(items);
					sceKernelUsleep(10000);
					continue;
				}

				consecutiveErrors = 0;
				g_portWedged.store(false, std::memory_order_release);
				bufIdx ^= 1;
			}
			else
			{
				sceKernelUsleep(10667);
			}

			// 4. Commit updated source positions under the lock only if generation matches.
			{
				AudioLockGuard guard;
				const uint64_t commitUs = sceKernelGetProcessTime();
				for (const auto &item : items)
				{
					auto it = g_sources.find(item.id);
					if (it == g_sources.end()) continue;
					PS4ALSource &src = it->second;
					if (src.generation != item.generation || src.state != AL_PLAYING) continue;

					src.samplePos = item.samplePos;
					src.queueProcessed = item.queueProcessed;
					src.prevGainL = item.gainL;
					src.prevGainR = item.gainR;
					src.lastMixTimeUs = commitUs;
					if (item.wrappedLoop)
					{
						src.lastReportedSec = 0.0;
					}
					if (item.stopped)
					{
						if (!item.hasQueue || src.queueProcessed >= src.queue.size())
						{
							src.state = AL_STOPPED;
							src.prevGainL = 0.0f;
							src.prevGainR = 0.0f;
						}
					}
				}
			}

			// Release any buffer references outside the lock.
			clearMixItemBuffers(items);
		}
		catch (...)
		{
			clearMixItemBuffers(items);
			sceKernelUsleep(10000);
		}
	}

	clearMixItemBuffers(items);
	return nullptr;
}

} // namespace

extern "C" {

// --- ALC functions ----------------------------------------------------------

ALC_API ALCdevice* ALC_APIENTRY alcOpenDevice(const ALCchar *) ALC_API_NOEXCEPT
{
	if (!ensureAudioMutex())
	{
		setAlcError(ALC_OUT_OF_MEMORY);
		return nullptr;
	}

	{
		AudioLockGuard guard;
		if (g_device != nullptr)
		{
			return g_device;
		}
	}

	int32_t port = openAudioOutPort();

	AudioLockGuard guard;
	if (g_device != nullptr)
	{
		if (port > 0) sceAudioOutClose(port);
		return g_device;
	}

	ALCdevice *dev = (ALCdevice *)calloc(1, sizeof(ALCdevice));
	if (!dev)
	{
		if (port > 0) sceAudioOutClose(port);
		setAlcError(ALC_OUT_OF_MEMORY);
		ps4AudioLog("[lime-ps4] alcOpenDevice calloc failed\n");
		return nullptr;
	}

	g_portHandle.store(port, std::memory_order_release);
	g_portWedged.store(false, std::memory_order_release);
	g_paused.store(false, std::memory_order_release);
	g_running.store(true, std::memory_order_release);

	// Always start the mixer thread (silent virtual-clock fallback when port <= 0)
	// so Conductor / onComplete / gameplay never freeze on audio hardware failure.
	if (pthread_create(&g_audioThread, nullptr, audioMixThread, nullptr) == 0)
	{
		g_threadStarted.store(true, std::memory_order_release);
		g_device = dev;
		ps4AudioLog("[lime-ps4] audio mixer thread started (mode=%s)\n",
		            port > 0 ? "SceAudioOut" : "virtual-clock fallback");
		return g_device;
	}

	g_running.store(false, std::memory_order_release);
	g_threadStarted.store(false, std::memory_order_release);
	if (port > 0)
	{
		sceAudioOutClose(port);
	}
	g_portHandle.store(-1, std::memory_order_release);
	free(dev);
	setAlcError(ALC_OUT_OF_MEMORY);
	ps4AudioLog("[lime-ps4] audio mixer pthread_create failed\n");
	return nullptr;
}

ALC_API ALCboolean ALC_APIENTRY alcCloseDevice(ALCdevice *device) ALC_API_NOEXCEPT
{
	if (!ensureAudioMutex()) return ALC_FALSE;

	bool shouldJoin = false;
	{
		AudioLockGuard guard;
		if (!device || device != g_device)
		{
			setAlcError(ALC_INVALID_DEVICE);
			return ALC_FALSE;
		}
		if (g_threadStarted.load(std::memory_order_acquire))
		{
			g_running.store(false, std::memory_order_release);
			shouldJoin = true;
		}
	}

	if (shouldJoin)
	{
		pthread_join(g_audioThread, nullptr);
		g_threadStarted.store(false, std::memory_order_release);
	}

	int32_t port = g_portHandle.exchange(-1, std::memory_order_acq_rel);
	if (port > 0)
	{
		if (!g_portWedged.load(std::memory_order_acquire))
		{
			sceAudioOutOutput(port, nullptr);
		}
		sceAudioOutClose(port);
	}
	g_portWedged.store(false, std::memory_order_release);

	std::unordered_map<ALuint, PS4ALSource> oldSources;
	std::unordered_map<ALuint, std::shared_ptr<PS4ALBuffer>> oldBuffers;
	{
		AudioLockGuard guard;
		oldSources.swap(g_sources);
		oldBuffers.swap(g_buffers);
		if (g_currentContext && g_currentContext->device == device)
		{
			g_currentContext = nullptr;
		}
		if (g_context && g_context->device == device)
		{
			free(g_context);
			g_context = nullptr;
		}
		free(g_device);
		g_device = nullptr;
	}
	// oldSources and oldBuffers destroy outside the lock.
	return ALC_TRUE;
}

ALC_API ALCcontext* ALC_APIENTRY alcCreateContext(ALCdevice *device, const ALCint *) ALC_API_NOEXCEPT
{
	if (!ensureAudioMutex()) return nullptr;
	AudioLockGuard guard;
	if (!device || device != g_device)
	{
		setAlcError(ALC_INVALID_DEVICE);
		return nullptr;
	}
	if (!g_context)
	{
		g_context = (ALCcontext *)calloc(1, sizeof(ALCcontext));
		if (!g_context)
		{
			setAlcError(ALC_OUT_OF_MEMORY);
			return nullptr;
		}
	}
	g_context->device = device;
	return g_context;
}

ALC_API ALCboolean ALC_APIENTRY alcMakeContextCurrent(ALCcontext *context) ALC_API_NOEXCEPT
{
	if (!ensureAudioMutex()) return ALC_FALSE;
	AudioLockGuard guard;
	g_currentContext = context;
	return ALC_TRUE;
}

ALC_API void ALC_APIENTRY alcProcessContext(ALCcontext *) ALC_API_NOEXCEPT
{
	g_paused.store(false, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcSuspendContext(ALCcontext *) ALC_API_NOEXCEPT
{
	g_paused.store(true, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcDestroyContext(ALCcontext *context) ALC_API_NOEXCEPT
{
	if (!context || !ensureAudioMutex()) return;
	AudioLockGuard guard;
	if (g_currentContext == context) g_currentContext = nullptr;
	if (g_context == context)
	{
		free(g_context);
		g_context = nullptr;
	}
}

ALC_API ALCcontext* ALC_APIENTRY alcGetCurrentContext(void) ALC_API_NOEXCEPT
{
	if (!ensureAudioMutex()) return nullptr;
	AudioLockGuard guard;
	return g_currentContext;
}

ALC_API ALCdevice* ALC_APIENTRY alcGetContextsDevice(ALCcontext *context) ALC_API_NOEXCEPT
{
	if (!context || !ensureAudioMutex()) return nullptr;
	AudioLockGuard guard;
	return context->device;
}

ALC_API ALCenum ALC_APIENTRY alcGetError(ALCdevice *) ALC_API_NOEXCEPT
{
	return g_alcError.exchange(ALC_NO_ERROR, std::memory_order_acq_rel);
}

ALC_API ALCboolean ALC_APIENTRY alcIsExtensionPresent(ALCdevice *, const ALCchar *) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALC_API const ALCchar* ALC_APIENTRY alcGetString(ALCdevice *, ALCenum param) ALC_API_NOEXCEPT
{
	switch (param)
	{
		case ALC_DEFAULT_DEVICE_SPECIFIER:
#ifdef ALC_DEFAULT_ALL_DEVICES_SPECIFIER
		case ALC_DEFAULT_ALL_DEVICES_SPECIFIER:
#endif
			return "PS4 AudioOut";
		case ALC_DEVICE_SPECIFIER:
#ifdef ALC_ALL_DEVICES_SPECIFIER
		case ALC_ALL_DEVICES_SPECIFIER:
#endif
			return "PS4 AudioOut\0";
		case ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER:
			return "";
		case ALC_CAPTURE_DEVICE_SPECIFIER:
			return "\0";
		case ALC_EXTENSIONS:
			return "";
		default:
			return "";
	}
}

ALC_API void ALC_APIENTRY alcGetIntegerv(ALCdevice *, ALCenum param, ALCsizei size, ALCint *values) ALC_API_NOEXCEPT
{
	if (!values || size <= 0) return;
	for (ALCsizei i = 0; i < size; i++) values[i] = 0;
	switch (param)
	{
		case ALC_MAJOR_VERSION:
			values[0] = 1;
			break;
		case ALC_MINOR_VERSION:
			values[0] = 1;
			break;
		case ALC_FREQUENCY:
			values[0] = kOutSampleRate;
			break;
		case ALC_REFRESH:
			values[0] = kOutSampleRate / (ALCint)kOutFrames;
			break;
		case ALC_SYNC:
			values[0] = ALC_FALSE;
			break;
		case ALC_MONO_SOURCES:
			values[0] = 255;
			break;
		case ALC_STEREO_SOURCES:
			values[0] = 255;
			break;
		case ALC_ATTRIBUTES_SIZE:
			values[0] = 1;
			break;
		case ALC_ALL_ATTRIBUTES:
			values[0] = 0;
			break;
		case ALC_CAPTURE_SAMPLES:
			values[0] = 0;
			break;
		default:
			values[0] = 0;
			break;
	}
}

ALC_API void ALC_APIENTRY alcDevicePauseSOFT(ALCdevice *) ALC_API_NOEXCEPT
{
	g_paused.store(true, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcDeviceResumeSOFT(ALCdevice *) ALC_API_NOEXCEPT
{
	g_paused.store(false, std::memory_order_release);
}

void ALC_APIENTRY alcEventCallbackSOFT(ALCEVENTPROCTYPESOFT, void *) ALC_API_NOEXCEPT {}

ALCboolean ALC_APIENTRY alcEventControlSOFT(ALCsizei, const ALCenum *, ALCboolean) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALCboolean ALC_APIENTRY alcReopenDeviceSOFT(ALCdevice *, const ALCchar *, const ALCint *) ALC_API_NOEXCEPT
{
	return ALC_TRUE;
}

ALC_API ALCdevice* ALC_APIENTRY alcCaptureOpenDevice(const ALCchar *, ALCuint, ALCenum, ALCsizei) ALC_API_NOEXCEPT
{
	return nullptr;
}

ALC_API ALCboolean ALC_APIENTRY alcCaptureCloseDevice(ALCdevice *) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALC_API void ALC_APIENTRY alcCaptureStart(ALCdevice *) ALC_API_NOEXCEPT {}
ALC_API void ALC_APIENTRY alcCaptureStop(ALCdevice *) ALC_API_NOEXCEPT {}
ALC_API void ALC_APIENTRY alcCaptureSamples(ALCdevice *, ALCvoid *, ALCsizei) ALC_API_NOEXCEPT {}

// --- AL global / state functions --------------------------------------------

AL_API void AL_APIENTRY alEnable(ALenum) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDisable(ALenum) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsEnabled(ALenum) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alDistanceModel(ALenum) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDopplerFactor(ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDopplerVelocity(ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alSpeedOfSound(ALfloat) AL_API_NOEXCEPT {}

AL_API ALenum AL_APIENTRY alGetError(void) AL_API_NOEXCEPT
{
	return g_alError.exchange(AL_NO_ERROR, std::memory_order_acq_rel);
}

AL_API const ALchar* AL_APIENTRY alGetString(ALenum param) AL_API_NOEXCEPT
{
	switch (param)
	{
		case AL_VENDOR:
			return "FNFunkin PS4";
		case AL_VERSION:
			return "1.1";
		case AL_RENDERER:
			return "SceAudioOut Software Mixer";
		case AL_EXTENSIONS:
			return "AL_EXT_FLOAT32 AL_SOFT_source_latency";
		default:
			return "";
	}
}

AL_API ALboolean AL_APIENTRY alIsExtensionPresent(const ALchar *extname) AL_API_NOEXCEPT
{
	if (!extname) return AL_FALSE;
	if (strcmp(extname, "AL_EXT_FLOAT32") == 0) return AL_TRUE;
	if (strcmp(extname, "AL_SOFT_source_latency") == 0) return AL_TRUE;
	return AL_FALSE;
}

AL_API void* AL_APIENTRY alGetProcAddress(const ALchar *) AL_API_NOEXCEPT { return nullptr; }
AL_API ALenum AL_APIENTRY alGetEnumValue(const ALchar *) AL_API_NOEXCEPT { return 0; }

AL_API ALboolean AL_APIENTRY alGetBoolean(ALenum) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alGetBooleanv(ALenum, ALboolean *values) AL_API_NOEXCEPT { if (values) values[0] = AL_FALSE; }
AL_API ALint AL_APIENTRY alGetInteger(ALenum) AL_API_NOEXCEPT { return 0; }
AL_API void AL_APIENTRY alGetIntegerv(ALenum, ALint *values) AL_API_NOEXCEPT { if (values) values[0] = 0; }
AL_API ALfloat AL_APIENTRY alGetFloat(ALenum) AL_API_NOEXCEPT { return 0.0f; }
AL_API void AL_APIENTRY alGetFloatv(ALenum, ALfloat *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0f; }
AL_API ALdouble AL_APIENTRY alGetDouble(ALenum) AL_API_NOEXCEPT { return 0.0; }
AL_API void AL_APIENTRY alGetDoublev(ALenum, ALdouble *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0; }

// --- Listener functions -----------------------------------------------------

AL_API void AL_APIENTRY alListenerf(ALenum param, ALfloat value) AL_API_NOEXCEPT
{
	if (param == AL_GAIN)
	{
		if (!std::isfinite(value))
		{
			setAlError(AL_INVALID_VALUE);
			return;
		}
		if (value < 0.0f) value = 0.0f;
		else if (value > kMaxGain) value = kMaxGain;
		AudioLockGuard guard;
		g_listenerGain = value;
	}
}

AL_API void AL_APIENTRY alListener3f(ALenum, ALfloat, ALfloat, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListenerfv(ALenum, const ALfloat *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListeneri(ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListener3i(ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListeneriv(ALenum, const ALint *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGetListenerf(ALenum param, ALfloat *value) AL_API_NOEXCEPT
{
	if (!value) return;
	if (param == AL_GAIN)
	{
		AudioLockGuard guard;
		*value = g_listenerGain;
	}
	else
	{
		*value = 0.0f;
	}
}

AL_API void AL_APIENTRY alGetListener3f(ALenum, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetListenerfv(ALenum param, ALfloat *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_GAIN)
	{
		AudioLockGuard guard;
		values[0] = g_listenerGain;
	}
	else if (param == AL_ORIENTATION)
	{
		values[0] = 0.0f;
		values[1] = 0.0f;
		values[2] = -1.0f;
		values[3] = 0.0f;
		values[4] = 1.0f;
		values[5] = 0.0f;
	}
	else if (param == AL_POSITION || param == AL_VELOCITY)
	{
		values[0] = 0.0f;
		values[1] = 0.0f;
		values[2] = 0.0f;
	}
	else
	{
		values[0] = 0.0f;
	}
}

AL_API void AL_APIENTRY alGetListeneri(ALenum, ALint *value) AL_API_NOEXCEPT { if (value) *value = 0; }

AL_API void AL_APIENTRY alGetListener3i(ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetListeneriv(ALenum param, ALint *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_POSITION || param == AL_VELOCITY)
	{
		values[0] = 0;
		values[1] = 0;
		values[2] = 0;
	}
	else
	{
		values[0] = 0;
	}
}

// --- Buffer functions -------------------------------------------------------

AL_API void AL_APIENTRY alGenBuffers(ALsizei n, ALuint *buffers) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !buffers) return;
	try
	{
		AudioLockGuard guard;
		for (ALsizei i = 0; i < n; i++)
		{
			ALuint id = g_nextBufferId++;
			if (id == 0) id = g_nextBufferId++;
			while (g_buffers.find(id) != g_buffers.end())
			{
				id = g_nextBufferId++;
				if (id == 0) id = g_nextBufferId++;
			}
			g_buffers[id] = std::make_shared<PS4ALBuffer>();
			buffers[i] = id;
		}
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API void AL_APIENTRY alDeleteBuffers(ALsizei n, const ALuint *buffers) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !buffers) return;
	try
	{
		// Destroy freed buffers outside g_audioMutex so free() never stalls mixing.
		std::vector<std::shared_ptr<PS4ALBuffer>> deferredFree;
		{
			AudioLockGuard guard;
			for (ALsizei i = 0; i < n; i++)
			{
				if (buffers[i] == 0) continue;
				auto it = g_buffers.find(buffers[i]);
				if (it == g_buffers.end())
				{
					setAlError(AL_INVALID_NAME);
					continue;
				}
				deferredFree.push_back(it->second);
				g_buffers.erase(it);
			}
		}
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API ALboolean AL_APIENTRY alIsBuffer(ALuint buffer) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	return (buffer != 0 && g_buffers.find(buffer) != g_buffers.end()) ? AL_TRUE : AL_FALSE;
}

AL_API void AL_APIENTRY alBufferData(ALuint buffer, ALenum format, const ALvoid *data, ALsizei size, ALsizei samplerate) AL_API_NOEXCEPT
{
	if (buffer == 0)
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	if (samplerate <= 0 || size < 0 || (size > 0 && !data))
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}

	try
	{
		auto buf = std::make_shared<PS4ALBuffer>();
		buf->sampleRate = samplerate;

		if (data && size > 0)
		{
			const uint8_t *srcBytes = (const uint8_t *)data;
			switch (format)
			{
				case AL_FORMAT_MONO16:
				{
					size_t count = (size_t)size / 2;
					buf->channels = 1;
					buf->frameCount = count;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						memcpy(buf->samples, data, count * 2);
					}
					break;
				}
				case AL_FORMAT_STEREO16:
				{
					size_t frames = (size_t)size / 4;
					size_t count = frames * 2;
					buf->channels = 2;
					buf->frameCount = frames;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						memcpy(buf->samples, data, frames * 4);
					}
					break;
				}
				case AL_FORMAT_MONO_FLOAT32:
				{
					size_t count = (size_t)size / 4;
					buf->channels = 1;
					buf->frameCount = count;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						for (size_t i = 0; i < count; i++)
						{
							float f = 0.0f;
							memcpy(&f, srcBytes + i * 4, 4);
							buf->samples[i] = floatToS16(f);
						}
					}
					break;
				}
				case AL_FORMAT_STEREO_FLOAT32:
				{
					size_t frames = (size_t)size / 8;
					size_t count = frames * 2;
					buf->channels = 2;
					buf->frameCount = frames;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						for (size_t i = 0; i < count; i++)
						{
							float f = 0.0f;
							memcpy(&f, srcBytes + i * 4, 4);
							buf->samples[i] = floatToS16(f);
						}
					}
					break;
				}
				case AL_FORMAT_MONO8:
				{
					size_t count = (size_t)size;
					buf->channels = 1;
					buf->frameCount = count;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						for (size_t i = 0; i < count; i++)
						{
							int v = (int)srcBytes[i] - 128;
							buf->samples[i] = (int16_t)(v < 0 ? v * 256 : (v * 32767) / 127);
						}
					}
					break;
				}
				case AL_FORMAT_STEREO8:
				{
					size_t frames = (size_t)size / 2;
					size_t count = frames * 2;
					buf->channels = 2;
					buf->frameCount = frames;
					buf->sampleCount = count;
					if (count > 0)
					{
						buf->samples = (int16_t *)malloc(count * sizeof(int16_t));
						if (!buf->samples)
						{
							ps4AudioLog("[lime-ps4] alBufferData OOM (%zu bytes)\n", count * sizeof(int16_t));
							setAlError(AL_OUT_OF_MEMORY);
							return;
						}
						for (size_t i = 0; i < count; i++)
						{
							int v = (int)srcBytes[i] - 128;
							buf->samples[i] = (int16_t)(v < 0 ? v * 256 : (v * 32767) / 127);
						}
					}
					break;
				}
				default:
					ps4AudioLog("[lime-ps4] alBufferData unsupported format: 0x%x (size=%d, rate=%d)\n",
					            (unsigned)format, (int)size, (int)samplerate);
					setAlError(AL_INVALID_ENUM);
					return;
			}
		}

		// oldBuf is freed after releasing g_audioMutex.
		std::shared_ptr<PS4ALBuffer> oldBuf;
		{
			AudioLockGuard guard;
			auto it = g_buffers.find(buffer);
			if (it == g_buffers.end())
			{
				setAlError(AL_INVALID_NAME);
				return;
			}
			oldBuf = std::move(it->second);
			it->second = buf;
			for (auto &kv : g_sources)
			{
				if (kv.second.bufferId == buffer)
				{
					kv.second.boundBuffer = buf;
					kv.second.generation++;
				}
			}
		}
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API void AL_APIENTRY alBufferf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBuffer3f(ALuint, ALenum, ALfloat, ALfloat, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferi(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBuffer3i(ALuint, ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGetBufferf(ALuint, ALenum, ALfloat *value) AL_API_NOEXCEPT { if (value) *value = 0.0f; }

AL_API void AL_APIENTRY alGetBuffer3f(ALuint, ALenum, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetBufferfv(ALuint, ALenum, ALfloat *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0f; }

AL_API void AL_APIENTRY alGetBufferi(ALuint buffer, ALenum param, ALint *value) AL_API_NOEXCEPT
{
	if (!value) return;
	AudioLockGuard guard;
	auto it = g_buffers.find(buffer);
	if (it == g_buffers.end() || !it->second)
	{
		*value = 0;
		setAlError(AL_INVALID_NAME);
		return;
	}
	const auto &buf = it->second;
	switch (param)
	{
		case AL_FREQUENCY:
			*value = buf->sampleRate;
			break;
		case AL_BITS:
			*value = 16;
			break;
		case AL_CHANNELS:
			*value = buf->channels;
			break;
		case AL_SIZE:
			*value = (ALint)(buf->sampleCount * sizeof(int16_t));
			break;
		default:
			*value = 0;
			setAlError(AL_INVALID_ENUM);
			break;
	}
}

AL_API void AL_APIENTRY alGetBuffer3i(ALuint, ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetBufferiv(ALuint buffer, ALenum param, ALint *values) AL_API_NOEXCEPT
{
	alGetBufferi(buffer, param, values);
}

// --- Source functions -------------------------------------------------------

AL_API void AL_APIENTRY alGenSources(ALsizei n, ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	try
	{
		AudioLockGuard guard;
		for (ALsizei i = 0; i < n; i++)
		{
			ALuint id = g_nextSourceId++;
			if (id == 0) id = g_nextSourceId++;
			while (g_sources.find(id) != g_sources.end())
			{
				id = g_nextSourceId++;
				if (id == 0) id = g_nextSourceId++;
			}
			g_sources[id] = PS4ALSource{};
			sources[i] = id;
		}
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API void AL_APIENTRY alDeleteSources(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	try
	{
		// Destroy detached buffer references outside g_audioMutex.
		std::vector<PS4ALSource> deferredFree;
		{
			AudioLockGuard guard;
			for (ALsizei i = 0; i < n; i++)
			{
				if (sources[i] == 0) continue;
				auto it = g_sources.find(sources[i]);
				if (it == g_sources.end())
				{
					setAlError(AL_INVALID_NAME);
					continue;
				}
				deferredFree.push_back(std::move(it->second));
				g_sources.erase(it);
			}
		}
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API ALboolean AL_APIENTRY alIsSource(ALuint source) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	return (source != 0 && g_sources.find(source) != g_sources.end()) ? AL_TRUE : AL_FALSE;
}

AL_API void AL_APIENTRY alSourcef(ALuint source, ALenum param, ALfloat value) AL_API_NOEXCEPT
{
	if (!std::isfinite(value))
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	PS4ALSource &src = it->second;
	switch (param)
	{
		case AL_GAIN:
			if (value < 0.0f) value = 0.0f;
			else if (value > kMaxGain) value = kMaxGain;
			src.gain = value;
			break;
		case AL_PITCH:
			if (value < 0.001f) value = 0.001f;
			else if (value > kMaxPitch) value = kMaxPitch;
			src.pitch = value;
			break;
		case AL_SEC_OFFSET:
			setSourceSecOffsetLocked(src, (double)value);
			break;
		case AL_SAMPLE_OFFSET:
			setSourceFrameOffsetLocked(src, (double)value);
			break;
		case AL_BYTE_OFFSET:
		{
			auto buf = getActiveBufferLocked(src);
			if (!buf && !src.queue.empty()) buf = src.queue[0].buf;
			if (buf && buf->channels > 0)
			{
				double bytesPerFrame = (double)(buf->channels * 2);
				setSourceFrameOffsetLocked(src, value < 0.0f ? 0.0 : (double)value / bytesPerFrame);
			}
			else
			{
				setSourceFrameOffsetLocked(src, 0.0);
			}
			break;
		}
		default:
			break;
	}
}

AL_API void AL_APIENTRY alSource3f(ALuint source, ALenum param, ALfloat v1, ALfloat v2, ALfloat v3) AL_API_NOEXCEPT
{
	if (param != AL_POSITION) return;
	if (!std::isfinite(v1) || !std::isfinite(v2) || !std::isfinite(v3))
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	it->second.pos[0] = v1;
	it->second.pos[1] = v2;
	it->second.pos[2] = v3;
}

AL_API void AL_APIENTRY alSourcefv(ALuint source, ALenum param, const ALfloat *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_POSITION)
	{
		alSource3f(source, param, values[0], values[1], values[2]);
	}
	else
	{
		alSourcef(source, param, values[0]);
	}
}

AL_API void AL_APIENTRY alSourcei(ALuint source, ALenum param, ALint value) AL_API_NOEXCEPT
{
	std::shared_ptr<PS4ALBuffer> oldBound;
	std::vector<QueuedEntry> oldQueue;
	{
		AudioLockGuard guard;
		auto it = g_sources.find(source);
		if (it == g_sources.end())
		{
			setAlError(AL_INVALID_NAME);
			return;
		}
		PS4ALSource &src = it->second;
		switch (param)
		{
			case AL_BUFFER:
				if (value != 0 && (src.state == AL_PLAYING || src.state == AL_PAUSED))
				{
					setAlError(AL_INVALID_OPERATION);
					return;
				}
				if (value != 0)
				{
					auto bit = g_buffers.find((ALuint)value);
					if (bit == g_buffers.end())
					{
						setAlError(AL_INVALID_NAME);
						return;
					}
					oldQueue.swap(src.queue);
					oldBound = std::move(src.boundBuffer);
					src.queueProcessed = 0;
					src.bufferId = (ALuint)value;
					src.boundBuffer = bit->second;
					src.samplePos = 0.0;
					src.lastReportedSec = 0.0;
					src.seekedWhileStopped = false;
					src.lastMixTimeUs = 0;
					src.prevGainL = 0.0f;
					src.prevGainR = 0.0f;
					src.generation++;
				}
				else
				{
					oldQueue.swap(src.queue);
					oldBound = std::move(src.boundBuffer);
					src.queueProcessed = 0;
					src.bufferId = 0;
					src.samplePos = 0.0;
					src.lastReportedSec = 0.0;
					src.seekedWhileStopped = false;
					src.lastMixTimeUs = 0;
					src.prevGainL = 0.0f;
					src.prevGainR = 0.0f;
					src.state = AL_INITIAL;
					src.generation++;
				}
				break;
			case AL_LOOPING:
				src.looping = (value != 0);
				break;
			case AL_SAMPLE_OFFSET:
				setSourceFrameOffsetLocked(src, value < 0 ? 0.0 : (double)value);
				break;
			case AL_BYTE_OFFSET:
			{
				auto buf = getActiveBufferLocked(src);
				if (!buf && !src.queue.empty()) buf = src.queue[0].buf;
				if (buf && buf->channels > 0)
				{
					double bytesPerFrame = (double)(buf->channels * 2);
					setSourceFrameOffsetLocked(src, value < 0 ? 0.0 : (double)value / bytesPerFrame);
				}
				else
				{
					setSourceFrameOffsetLocked(src, 0.0);
				}
				break;
			}
			default:
				break;
		}
	}
	// oldBound and oldQueue destroy outside the lock.
}

AL_API void AL_APIENTRY alSource3i(ALuint, ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alSourceiv(ALuint source, ALenum param, const ALint *values) AL_API_NOEXCEPT
{
	if (!values) return;
	alSourcei(source, param, values[0]);
}

AL_API void AL_APIENTRY alGetSourcef(ALuint source, ALenum param, ALfloat *value) AL_API_NOEXCEPT
{
	if (!value) return;
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		*value = 0.0f;
		setAlError(AL_INVALID_NAME);
		return;
	}
	const PS4ALSource &src = it->second;
	switch (param)
	{
		case AL_GAIN:
			*value = src.gain;
			break;
		case AL_PITCH:
			*value = src.pitch;
			break;
		case AL_SEC_OFFSET:
			*value = (ALfloat)getSourceSecOffsetLocked(src, true);
			break;
		case AL_SAMPLE_OFFSET:
			*value = (ALfloat)getSourceFrameOffsetLocked(src, true);
			break;
		case AL_BYTE_OFFSET:
		{
			auto buf = getActiveBufferLocked(src);
			if (!buf && !src.queue.empty()) buf = src.queue[0].buf;
			*value = buf ? (ALfloat)(getSourceFrameOffsetLocked(src, true) * (double)(buf->channels * 2)) : 0.0f;
			break;
		}
		default:
			*value = 0.0f;
			break;
	}
}

AL_API void AL_APIENTRY alGetSource3f(ALuint source, ALenum param, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (param == AL_POSITION)
	{
		AudioLockGuard guard;
		auto it = g_sources.find(source);
		if (it != g_sources.end())
		{
			if (v1) *v1 = it->second.pos[0];
			if (v2) *v2 = it->second.pos[1];
			if (v3) *v3 = it->second.pos[2];
			return;
		}
		setAlError(AL_INVALID_NAME);
	}
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetSourcefv(ALuint source, ALenum param, ALfloat *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_POSITION)
	{
		alGetSource3f(source, param, &values[0], &values[1], &values[2]);
	}
	else
	{
		alGetSourcef(source, param, values);
	}
}

AL_API void AL_APIENTRY alGetSourcedvSOFT(ALuint source, ALenum param, ALdouble *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_SEC_OFFSET_LATENCY_SOFT)
	{
		{
			AudioLockGuard guard;
			auto it = g_sources.find(source);
			if (it != g_sources.end())
			{
				values[0] = getSourceSecOffsetLocked(it->second, true);
			}
			else
			{
				values[0] = 0.0;
				setAlError(AL_INVALID_NAME);
			}
		}
		values[1] = (double)(kOutFrames * 2) / (double)kOutSampleRate;
	}
	else
	{
		values[0] = 0.0;
		values[1] = 0.0;
		setAlError(AL_INVALID_ENUM);
	}
}

AL_API void AL_APIENTRY alGetSourcei(ALuint source, ALenum param, ALint *value) AL_API_NOEXCEPT
{
	if (!value) return;
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		*value = 0;
		setAlError(AL_INVALID_NAME);
		return;
	}
	const PS4ALSource &src = it->second;
	switch (param)
	{
		case AL_SOURCE_STATE:
			*value = src.state;
			break;
		case AL_BUFFER:
			*value = src.queue.empty() ? (ALint)src.bufferId
			                           : (src.queueProcessed < src.queue.size() ? (ALint)src.queue[src.queueProcessed].id : 0);
			break;
		case AL_BUFFERS_QUEUED:
			*value = (ALint)src.queue.size();
			break;
		case AL_BUFFERS_PROCESSED:
			*value = (ALint)src.queueProcessed;
			break;
		case AL_LOOPING:
			*value = src.looping ? AL_TRUE : AL_FALSE;
			break;
		case AL_SOURCE_TYPE:
			if (!src.queue.empty()) *value = AL_STREAMING;
			else if (src.bufferId != 0) *value = AL_STATIC;
			else *value = AL_UNDETERMINED;
			break;
		case AL_SAMPLE_OFFSET:
			*value = (ALint)getSourceFrameOffsetLocked(src, true);
			break;
		case AL_BYTE_OFFSET:
		{
			auto buf = getActiveBufferLocked(src);
			if (!buf && !src.queue.empty()) buf = src.queue[0].buf;
			*value = buf ? (ALint)(getSourceFrameOffsetLocked(src, true) * (double)(buf->channels * 2)) : 0;
			break;
		}
		default:
			*value = 0;
			break;
	}
}

AL_API void AL_APIENTRY alGetSource3i(ALuint, ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetSourceiv(ALuint source, ALenum param, ALint *values) AL_API_NOEXCEPT
{
	alGetSourcei(source, param, values);
}

AL_API void AL_APIENTRY alSourcePlay(ALuint source) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	PS4ALSource &src = it->second;
	const bool wasPlaying = (src.state == AL_PLAYING);
	if (src.state == AL_STOPPED && !src.seekedWhileStopped)
	{
		src.samplePos = 0.0;
		src.queueProcessed = 0;
		src.lastReportedSec = 0.0;
	}
	src.seekedWhileStopped = false;
	if (sourceHasPlayableBufferLocked(src))
	{
		src.state = AL_PLAYING;
		if (!wasPlaying)
		{
			src.prevGainL = 0.0f;
			src.prevGainR = 0.0f;
		}
		src.lastMixTimeUs = sceKernelGetProcessTime();
		src.generation++;
	}
	else
	{
		src.state = AL_STOPPED;
		src.lastReportedSec = 0.0;
		src.prevGainL = 0.0f;
		src.prevGainR = 0.0f;
		src.generation++;
		ps4AudioLog("[lime-ps4] alSourcePlay(src=%u): no playable buffer (buf=%u, queue=%zu)\n",
		            (unsigned)source, (unsigned)src.bufferId, src.queue.size());
	}
}

AL_API void AL_APIENTRY alSourcePlayv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourcePlay(sources[i]);
}

AL_API void AL_APIENTRY alSourcePause(ALuint source) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	if (it->second.state == AL_PLAYING)
	{
		it->second.state = AL_PAUSED;
		it->second.prevGainL = 0.0f;
		it->second.prevGainR = 0.0f;
		it->second.generation++;
	}
}

AL_API void AL_APIENTRY alSourcePausev(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourcePause(sources[i]);
}

AL_API void AL_APIENTRY alSourceStop(ALuint source) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	PS4ALSource &src = it->second;
	src.state = AL_STOPPED;
	src.samplePos = 0.0;
	src.lastReportedSec = 0.0;
	src.seekedWhileStopped = false;
	src.queueProcessed = src.queue.size();
	src.prevGainL = 0.0f;
	src.prevGainR = 0.0f;
	src.generation++;
}

AL_API void AL_APIENTRY alSourceStopv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourceStop(sources[i]);
}

AL_API void AL_APIENTRY alSourceRewind(ALuint source) AL_API_NOEXCEPT
{
	AudioLockGuard guard;
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		setAlError(AL_INVALID_NAME);
		return;
	}
	PS4ALSource &src = it->second;
	src.state = AL_INITIAL;
	src.samplePos = 0.0;
	src.lastReportedSec = 0.0;
	src.seekedWhileStopped = false;
	src.queueProcessed = 0;
	src.prevGainL = 0.0f;
	src.prevGainR = 0.0f;
	src.lastMixTimeUs = sceKernelGetProcessTime();
	src.generation++;
}

AL_API void AL_APIENTRY alSourceRewindv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (n == 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourceRewind(sources[i]);
}

AL_API void AL_APIENTRY alSourceQueueBuffers(ALuint source, ALsizei nb, const ALuint *buffers) AL_API_NOEXCEPT
{
	if (nb < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (nb == 0 || !buffers) return;
	try
	{
		AudioLockGuard guard;
		auto it = g_sources.find(source);
		if (it == g_sources.end())
		{
			setAlError(AL_INVALID_NAME);
			return;
		}
		if (it->second.bufferId != 0)
		{
			setAlError(AL_INVALID_OPERATION);
			return;
		}
		for (ALsizei i = 0; i < nb; i++)
		{
			if (buffers[i] != 0 && g_buffers.find(buffers[i]) == g_buffers.end())
			{
				setAlError(AL_INVALID_NAME);
				return;
			}
		}
		for (ALsizei i = 0; i < nb; i++)
		{
			std::shared_ptr<PS4ALBuffer> buf;
			if (buffers[i] != 0)
			{
				buf = g_buffers[buffers[i]];
			}
			it->second.queue.push_back(QueuedEntry{buffers[i], std::move(buf)});
		}
		it->second.generation++;
	}
	catch (...)
	{
		setAlError(AL_OUT_OF_MEMORY);
	}
}

AL_API void AL_APIENTRY alSourceUnqueueBuffers(ALuint source, ALsizei nb, ALuint *buffers) AL_API_NOEXCEPT
{
	if (nb < 0)
	{
		setAlError(AL_INVALID_VALUE);
		return;
	}
	if (nb == 0 || !buffers) return;

	// Zero output first so Lime's OpenALBindings never wraps uninitialized IDs
	// with gc_al_buffer finalizers on error.
	memset(buffers, 0, (size_t)nb * sizeof(ALuint));

	try
	{
		std::vector<QueuedEntry> deferredFree;
		{
			AudioLockGuard guard;
			auto it = g_sources.find(source);
			if (it == g_sources.end())
			{
				setAlError(AL_INVALID_NAME);
				return;
			}
			PS4ALSource &src = it->second;
			if ((size_t)nb > src.queueProcessed)
			{
				setAlError(AL_INVALID_VALUE);
				return;
			}
			deferredFree.reserve((size_t)nb);
			for (ALsizei i = 0; i < nb; i++)
			{
				buffers[i] = src.queue[(size_t)i].id;
				deferredFree.push_back(std::move(src.queue[(size_t)i]));
			}
			src.queue.erase(src.queue.begin(), src.queue.begin() + nb);
			src.queueProcessed -= (size_t)nb;
			src.generation++;
		}
	}
	catch (...)
	{
		memset(buffers, 0, (size_t)nb * sizeof(ALuint));
		setAlError(AL_OUT_OF_MEMORY);
	}
}

// --- EFX no-op stubs --------------------------------------------------------

AL_API void AL_APIENTRY alGenEffects(ALsizei n, ALuint *effects) AL_API_NOEXCEPT
{
	if (n <= 0 || !effects) return;
	AudioLockGuard guard;
	for (ALsizei i = 0; i < n; i++)
	{
		ALuint id = g_nextDummyId++;
		if (id == 0) id = g_nextDummyId++;
		effects[i] = id;
	}
}
AL_API void AL_APIENTRY alDeleteEffects(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsEffect(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alEffecti(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGenFilters(ALsizei n, ALuint *filters) AL_API_NOEXCEPT
{
	if (n <= 0 || !filters) return;
	AudioLockGuard guard;
	for (ALsizei i = 0; i < n; i++)
	{
		ALuint id = g_nextDummyId++;
		if (id == 0) id = g_nextDummyId++;
		filters[i] = id;
	}
}
AL_API void AL_APIENTRY alDeleteFilters(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsFilter(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alFilteri(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alFilterf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alGetFilteri(ALuint, ALenum, ALint *iValue) AL_API_NOEXCEPT { if (iValue) *iValue = 0; }

AL_API void AL_APIENTRY alGenAuxiliaryEffectSlots(ALsizei n, ALuint *slots) AL_API_NOEXCEPT
{
	if (n <= 0 || !slots) return;
	AudioLockGuard guard;
	for (ALsizei i = 0; i < n; i++)
	{
		ALuint id = g_nextDummyId++;
		if (id == 0) id = g_nextDummyId++;
		slots[i] = id;
	}
}
AL_API void AL_APIENTRY alDeleteAuxiliaryEffectSlots(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsAuxiliaryEffectSlot(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alAuxiliaryEffectSloti(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}

} // extern "C"

#endif // LIME_OPENAL
