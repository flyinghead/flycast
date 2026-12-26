#include "audiostream.h"
#include "cfg/option.h"
#include "emulator.h"
#include <cstring>
#include <mutex>
#include <nowide/cstdio.hpp>

static void registerForEvents();

struct SoundFrame { s16 l; s16 r; };

static SoundFrame Buffer[SAMPLE_COUNT];
static u32 writePtr;  // next sample index

static AudioBackend *currentBackend;
std::vector<AudioBackend *> *AudioBackend::backends;

static bool audio_recording_started;
static bool eight_khz;

static std::mutex captureMutex;
static FILE *captureFile;
static u64 captureDataBytes;
static SoundFrame captureBuffer[SAMPLE_COUNT];
static u32 captureWritePtr;

static void writeLe16(u8 *dst, u16 v)
{
	dst[0] = (u8)(v & 0xff);
	dst[1] = (u8)((v >> 8) & 0xff);
}

static void writeLe32(u8 *dst, u32 v)
{
	dst[0] = (u8)(v & 0xff);
	dst[1] = (u8)((v >> 8) & 0xff);
	dst[2] = (u8)((v >> 16) & 0xff);
	dst[3] = (u8)((v >> 24) & 0xff);
}

static void writeWavHeader(FILE *f, u32 dataBytes)
{
	u8 hdr[44];
	std::memcpy(hdr + 0, "RIFF", 4);
	writeLe32(hdr + 4, 36 + dataBytes);
	std::memcpy(hdr + 8, "WAVE", 4);
	std::memcpy(hdr + 12, "fmt ", 4);
	writeLe32(hdr + 16, 16);        // PCM chunk size
	writeLe16(hdr + 20, 1);         // PCM format
	writeLe16(hdr + 22, 2);         // stereo
	writeLe32(hdr + 24, 44100);     // Dreamcast AICA native rate
	writeLe32(hdr + 28, 44100 * 4); // byte rate
	writeLe16(hdr + 32, 4);         // block align
	writeLe16(hdr + 34, 16);        // bits per sample
	std::memcpy(hdr + 36, "data", 4);
	writeLe32(hdr + 40, dataBytes);
	std::fseek(f, 0, SEEK_SET);
	std::fwrite(hdr, sizeof(hdr), 1, f);
}

static void flushCaptureLocked()
{
	if (captureFile != nullptr && captureWritePtr > 0) {
		size_t bytes = (size_t)captureWritePtr * sizeof(SoundFrame);
		if (std::fwrite(captureBuffer, 1, bytes, captureFile) == bytes)
			captureDataBytes += bytes;
		captureWritePtr = 0;
	}
}

bool StartAudioCapture(const std::string& path, std::string& error)
{
	StopAudioCapture();
	FILE *f = nowide::fopen(path.c_str(), "wb");
	if (f == nullptr) {
		error = "Failed to open audio capture file: " + path;
		return false;
	}
	writeWavHeader(f, 0);
	std::lock_guard<std::mutex> lock(captureMutex);
	captureFile = f;
	captureDataBytes = 0;
	captureWritePtr = 0;
	return true;
}

void StopAudioCapture()
{
	std::lock_guard<std::mutex> lock(captureMutex);
	if (captureFile == nullptr)
		return;
	flushCaptureLocked();
	u32 dataBytes = captureDataBytes > 0xffffffffULL ? 0xffffffffU : (u32)captureDataBytes;
	writeWavHeader(captureFile, dataBytes);
	std::fclose(captureFile);
	captureFile = nullptr;
}

AudioBackend *AudioBackend::getBackend(const std::string& slug)
{
	if (backends == nullptr)
		return nullptr;
	if (slug == "auto")
	{
		// Prefer sdl2 if available and avoid the null driver
		AudioBackend *sdlBackend = nullptr;
		AudioBackend *autoBackend = nullptr;
		for (auto backend : *backends)
		{
			if (backend->slug == "sdl2")
				sdlBackend = backend;
			if (backend->slug != "null" && autoBackend == nullptr)
				autoBackend = backend;
		}
		if (sdlBackend != nullptr)
			autoBackend = sdlBackend;
		if (autoBackend == nullptr)
			autoBackend = backends->front();
		INFO_LOG(AUDIO, "Auto-selected audio backend \"%s\" (%s).", autoBackend->slug.c_str(), autoBackend->getName().c_str());

		return autoBackend;
	}
	for (auto backend : *backends)
	{
		if (backend->slug == slug)
			return backend;
	}
	WARN_LOG(AUDIO, "WARNING: Audio backend \"%s\" not found!", slug.c_str());
	return nullptr;
}

void WriteSample(s16 r, s16 l)
{
	{
		std::lock_guard<std::mutex> lock(captureMutex);
		if (captureFile != nullptr) {
			captureBuffer[captureWritePtr].l = l;
			captureBuffer[captureWritePtr].r = r;
			if (++captureWritePtr == SAMPLE_COUNT)
				flushCaptureLocked();
		}
	}

	Buffer[writePtr].r = r * config::AudioVolume.dbPower();
	Buffer[writePtr].l = l * config::AudioVolume.dbPower();

	if (++writePtr == SAMPLE_COUNT)
	{
		if (currentBackend != nullptr)
			currentBackend->push(Buffer, SAMPLE_COUNT, config::LimitFPS);
		writePtr = 0;
	}
}

void InitAudio()
{
	registerForEvents();
	TermAudio();

	std::string slug = config::AudioBackend;
	currentBackend = AudioBackend::getBackend(slug);
	if (currentBackend == nullptr && slug != "auto")
	{
		slug = "auto";
		currentBackend = AudioBackend::getBackend(slug);
	}
	if (currentBackend != nullptr)
	{
		INFO_LOG(AUDIO, "Initializing audio backend \"%s\" (%s)...", currentBackend->slug.c_str(), currentBackend->getName().c_str());
		if (!currentBackend->init())
		{
			currentBackend = nullptr;
			if (slug != "auto")
			{
				WARN_LOG(AUDIO, "Audio driver %s failed to initialize. Defaulting to 'auto'", slug.c_str());
				slug = "auto";
				currentBackend = AudioBackend::getBackend(slug);
				if (!currentBackend->init())
					currentBackend = nullptr;
			}
		}
	}

	if (currentBackend == nullptr)
	{
		WARN_LOG(AUDIO, "Running without audio!");
		return;
	}

	if (audio_recording_started)
	{
		// Restart recording
		audio_recording_started = false;
		StartAudioRecording(eight_khz);
	}
}

void TermAudio()
{
	if (currentBackend == nullptr)
		return;

	// Save recording state before stopping
	bool rec_started = audio_recording_started;
	StopAudioRecording();
	audio_recording_started = rec_started;
	currentBackend->term();
	INFO_LOG(AUDIO, "Terminating audio backend \"%s\" (%s)...", currentBackend->slug.c_str(), currentBackend->getName().c_str());
	currentBackend = nullptr;
}

void StartAudioRecording(bool eight_khz)
{
	::eight_khz = eight_khz;
	if (currentBackend != nullptr)
		audio_recording_started = currentBackend->initRecord(eight_khz ? 8000 : 11025);
	else
		// might be called between TermAudio/InitAudio
		audio_recording_started = true;
}

u32 RecordAudio(void *buffer, u32 samples)
{
	if (!audio_recording_started || currentBackend == nullptr)
		return 0;
	return currentBackend->record(buffer, samples);
}

void StopAudioRecording()
{
	// might be called between TermAudio/InitAudio
	if (audio_recording_started && currentBackend != nullptr)
		currentBackend->termRecord();
	audio_recording_started = false;
}

static void registerForEvents()
{
	static bool done;
	if (done)
		return;
	done = true;
	// Empty the audio buffer when loading a state or terminating the game
	const auto& callback = [](Event, void *) {
		writePtr = 0;
	};
	EventManager::listen(Event::Terminate, callback);
	EventManager::listen(Event::Terminate, [](Event, void *) { StopAudioCapture(); });
	EventManager::listen(Event::LoadState, callback);
}


