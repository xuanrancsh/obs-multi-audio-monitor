#include "multi-audio-filter.h"

#include <obs-module.h>
#include <plugin-support.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#endif

namespace {

constexpr int MAX_OUTPUT_DEVICES = 5;
constexpr size_t RING_BUFFER_FRAMES = 16384; // Power of 2 for fast masking

struct AudioDeviceInfo {
	std::string id;
	std::string name;
};

// Lock-free Single-Producer Single-Consumer (SPSC) stereo float ring buffer
class StereoRingBuffer {
public:
	StereoRingBuffer() : buffer_(RING_BUFFER_FRAMES * 2, 0.0f) {}

	void push(const float *left, const float *right, size_t frames)
	{
		const size_t writePos = writeIndex_.load(std::memory_order_relaxed);
		const size_t readPos = readIndex_.load(std::memory_order_acquire);
		const size_t available = RING_BUFFER_FRAMES - (writePos - readPos);

		const size_t toWrite = std::min(frames, available);
		for (size_t i = 0; i < toWrite; ++i) {
			const size_t idx = ((writePos + i) & (RING_BUFFER_FRAMES - 1)) * 2;
			buffer_[idx] = left[i];
			buffer_[idx + 1] = right ? right[i] : left[i];
		}
		writeIndex_.store(writePos + toWrite, std::memory_order_release);
	}

	size_t available_read() const
	{
		const size_t writePos = writeIndex_.load(std::memory_order_acquire);
		const size_t readPos = readIndex_.load(std::memory_order_relaxed);
		return writePos - readPos;
	}

	// Drop oldest frames to keep latency bounded in 0-latency mode
	void drop_to(size_t keepFrames)
	{
		const size_t writePos = writeIndex_.load(std::memory_order_acquire);
		const size_t readPos = readIndex_.load(std::memory_order_relaxed);
		const size_t avail = writePos - readPos;
		if (avail > keepFrames) {
			readIndex_.store(writePos - keepFrames, std::memory_order_release);
		}
	}

	size_t pop_resampled(float *outInterleaved, size_t outFrames, uint32_t outChannels,
			     uint32_t inRate, uint32_t outRate, float volume, double &phase)
	{
		const size_t writePos = writeIndex_.load(std::memory_order_acquire);
		const size_t readPos = readIndex_.load(std::memory_order_relaxed);
		const size_t avail = writePos - readPos;

		if (avail < 2 || inRate == 0 || outRate == 0) {
			std::fill_n(outInterleaved, outFrames * outChannels, 0.0f);
			return 0;
		}

		const double step = static_cast<double>(inRate) / static_cast<double>(outRate);
		size_t consumed = 0;

		for (size_t i = 0; i < outFrames; ++i) {
			const size_t idx0 = static_cast<size_t>(phase);
			if (idx0 + 1 >= avail) {
				// Underrun: pad remaining with silence
				std::fill_n(outInterleaved + i * outChannels,
					    (outFrames - i) * outChannels, 0.0f);
				break;
			}

			const float frac = static_cast<float>(phase - static_cast<double>(idx0));
			const size_t r0 = ((readPos + idx0) & (RING_BUFFER_FRAMES - 1)) * 2;
			const size_t r1 = ((readPos + idx0 + 1) & (RING_BUFFER_FRAMES - 1)) * 2;

			const float l = (buffer_[r0] + (buffer_[r1] - buffer_[r0]) * frac) * volume;
			const float r = (buffer_[r0 + 1] + (buffer_[r1 + 1] - buffer_[r0 + 1]) * frac) * volume;

			if (outChannels == 1) {
				outInterleaved[i] = 0.5f * (l + r);
			} else {
				outInterleaved[i * outChannels + 0] = l;
				outInterleaved[i * outChannels + 1] = r;
				for (uint32_t ch = 2; ch < outChannels; ++ch) {
					outInterleaved[i * outChannels + ch] = 0.0f;
				}
			}

			phase += step;
			const size_t advance = static_cast<size_t>(phase);
			if (advance > 0) {
				consumed += advance;
				phase -= static_cast<double>(advance);
			}
		}

		const size_t actualConsume = std::min(consumed, avail);
		readIndex_.store(readPos + actualConsume, std::memory_order_release);
		return outFrames;
	}

	void clear()
	{
		readIndex_.store(writeIndex_.load(std::memory_order_acquire), std::memory_order_release);
	}

private:
	std::vector<float> buffer_;
	std::atomic<size_t> writeIndex_{0};
	std::atomic<size_t> readIndex_{0};
};

#ifdef _WIN32

std::string wide_to_utf8(const wchar_t *wstr)
{
	if (!wstr)
		return {};
	int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
	if (len <= 1)
		return {};
	std::string res(static_cast<size_t>(len - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wstr, -1, &res[0], len, nullptr, nullptr);
	return res;
}

std::wstring utf8_to_wide(const std::string &str)
{
	if (str.empty())
		return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
	if (len <= 1)
		return {};
	std::wstring res(static_cast<size_t>(len - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, &res[0], len);
	return res;
}

std::vector<AudioDeviceInfo> enumerate_render_devices()
{
	std::vector<AudioDeviceInfo> devices;
	HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	bool needUninit = SUCCEEDED(hrCo);

	IMMDeviceEnumerator *enumerator = nullptr;
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
				      __uuidof(IMMDeviceEnumerator),
				      reinterpret_cast<void **>(&enumerator));
	if (FAILED(hr) || !enumerator) {
		if (needUninit)
			CoUninitialize();
		return devices;
	}

	IMMDeviceCollection *collection = nullptr;
	hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
	if (SUCCEEDED(hr) && collection) {
		UINT count = 0;
		collection->GetCount(&count);
		for (UINT i = 0; i < count; ++i) {
			IMMDevice *device = nullptr;
			if (SUCCEEDED(collection->Item(i, &device)) && device) {
				LPWSTR devId = nullptr;
				device->GetId(&devId);

				IPropertyStore *props = nullptr;
				std::string friendlyName = "Unknown Audio Device";
				if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
					PROPVARIANT varName;
					PropVariantInit(&varName);
					if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
					    varName.vt == VT_LPWSTR && varName.pwszVal) {
						friendlyName = wide_to_utf8(varName.pwszVal);
					}
					PropVariantClear(&varName);
					props->Release();
				}

				if (devId) {
					devices.push_back({wide_to_utf8(devId), friendlyName});
					CoTaskMemFree(devId);
				}
				device->Release();
			}
		}
		collection->Release();
	}

	enumerator->Release();
	if (needUninit)
		CoUninitialize();
	return devices;
}

#else

std::vector<AudioDeviceInfo> enumerate_render_devices()
{
	return {};
}

#endif

class DeviceOutputWorker {
public:
	DeviceOutputWorker() = default;
	~DeviceOutputWorker() { stop(); }

	void configure(const std::string &deviceId, float volume, bool zeroLatency, uint32_t inSampleRate)
	{
		volume_.store(volume, std::memory_order_relaxed);
		zeroLatency_.store(zeroLatency, std::memory_order_relaxed);
		inSampleRate_.store(inSampleRate, std::memory_order_relaxed);

		if (deviceId != currentDeviceId_) {
			stop();
			currentDeviceId_ = deviceId;
			if (!currentDeviceId_.empty()) {
				start();
			}
		}
	}

	void push_audio(const float *left, const float *right, size_t frames)
	{
		if (running_.load(std::memory_order_relaxed)) {
			ring_.push(left, right, frames);
		}
	}

	void stop()
	{
		running_.store(false, std::memory_order_release);
#ifdef _WIN32
		if (stopEvent_) {
			SetEvent(stopEvent_);
		}
#endif
		if (thread_.joinable()) {
			thread_.join();
		}
#ifdef _WIN32
		if (stopEvent_) {
			CloseHandle(stopEvent_);
			stopEvent_ = nullptr;
		}
#endif
		ring_.clear();
	}

private:
	void start()
	{
		running_.store(true, std::memory_order_release);
#ifdef _WIN32
		stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#endif
		thread_ = std::thread(&DeviceOutputWorker::worker_loop, this);
	}

	void worker_loop()
	{
#ifdef _WIN32
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);

		DWORD taskIndex = 0;
		HANDLE avrtHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

		IMMDeviceEnumerator *enumerator = nullptr;
		IMMDevice *device = nullptr;
		IAudioClient *audioClient = nullptr;
		IAudioRenderClient *renderClient = nullptr;
		WAVEFORMATEX *mixFormat = nullptr;
		HANDLE audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

		auto cleanup = [&]() {
			if (audioClient) {
				audioClient->Stop();
				audioClient->Release();
			}
			if (renderClient)
				renderClient->Release();
			if (mixFormat)
				CoTaskMemFree(mixFormat);
			if (device)
				device->Release();
			if (enumerator)
				enumerator->Release();
			if (audioEvent)
				CloseHandle(audioEvent);
			if (avrtHandle)
				AvRevertMmThreadCharacteristics(avrtHandle);
			CoUninitialize();
		};

		if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
					    __uuidof(IMMDeviceEnumerator),
					    reinterpret_cast<void **>(&enumerator))) ||
		    !enumerator) {
			cleanup();
			return;
		}

		std::wstring wId = utf8_to_wide(currentDeviceId_);
		if (FAILED(enumerator->GetDevice(wId.c_str(), &device)) || !device) {
			cleanup();
			return;
		}

		if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
					    reinterpret_cast<void **>(&audioClient))) ||
		    !audioClient) {
			cleanup();
			return;
		}

		if (FAILED(audioClient->GetMixFormat(&mixFormat)) || !mixFormat) {
			cleanup();
			return;
		}

		REFERENCE_TIME defaultPeriod = 0;
		REFERENCE_TIME minPeriod = 0;
		audioClient->GetDevicePeriod(&defaultPeriod, &minPeriod);

		const bool isZeroLatency = zeroLatency_.load(std::memory_order_relaxed);
		const REFERENCE_TIME bufferDuration = isZeroLatency ? minPeriod : (defaultPeriod * 2);

		HRESULT hr = audioClient->Initialize(
			AUDCLNT_SHAREMODE_SHARED,
			AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
			bufferDuration, 0, mixFormat, nullptr);

		if (FAILED(hr)) {
			// Fallback to default period if minPeriod is rejected
			hr = audioClient->Initialize(
				AUDCLNT_SHAREMODE_SHARED,
				AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
				defaultPeriod, 0, mixFormat, nullptr);
		}

		if (FAILED(hr)) {
			cleanup();
			return;
		}

		if (FAILED(audioClient->SetEventHandle(audioEvent))) {
			cleanup();
			return;
		}

		UINT32 bufferFrameCount = 0;
		if (FAILED(audioClient->GetBufferSize(&bufferFrameCount)) || bufferFrameCount == 0) {
			cleanup();
			return;
		}

		if (FAILED(audioClient->GetService(__uuidof(IAudioRenderClient),
						   reinterpret_cast<void **>(&renderClient))) ||
		    !renderClient) {
			cleanup();
			return;
		}

		// Determine if format is IEEE float or 16-bit PCM
		bool isFloat = (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
		if (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFormat->cbSize >= 22) {
			auto *ext = reinterpret_cast<WAVEFORMATEXTENSIBLE *>(mixFormat);
			if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
				isFloat = true;
			}
		}

		const uint32_t outChannels = mixFormat->nChannels;
		const uint32_t outRate = mixFormat->nSamplesPerSec;
		std::vector<float> tempFloat(bufferFrameCount * outChannels, 0.0f);
		double phase = 0.0;

		if (FAILED(audioClient->Start())) {
			cleanup();
			return;
		}

		HANDLE waitHandles[2] = {audioEvent, stopEvent_};
		while (running_.load(std::memory_order_acquire)) {
			DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 100);
			if (waitRes == WAIT_OBJECT_0 + 1) {
				break;
			}
			if (waitRes != WAIT_OBJECT_0) {
				continue;
			}

			UINT32 padding = 0;
			if (FAILED(audioClient->GetCurrentPadding(&padding))) {
				break;
			}

			const UINT32 framesAvailable = bufferFrameCount - padding;
			if (framesAvailable == 0) {
				continue;
			}

			const uint32_t inRate = inSampleRate_.load(std::memory_order_relaxed);
			if (zeroLatency_.load(std::memory_order_relaxed)) {
				// Keep at most ~2 render periods in the ring buffer to guarantee near-0 latency
				const size_t maxKeep = std::max<size_t>(framesAvailable * 2, 256);
				ring_.drop_to(maxKeep);
			}

			BYTE *data = nullptr;
			if (SUCCEEDED(renderClient->GetBuffer(framesAvailable, &data)) && data) {
				const float vol = volume_.load(std::memory_order_relaxed);
				ring_.pop_resampled(tempFloat.data(), framesAvailable, outChannels,
						    inRate, outRate, vol, phase);

				if (isFloat) {
					std::memcpy(data, tempFloat.data(),
						    framesAvailable * outChannels * sizeof(float));
				} else if (mixFormat->wBitsPerSample == 16) {
					auto *pcm16 = reinterpret_cast<int16_t *>(data);
					const size_t totalSamples =
						static_cast<size_t>(framesAvailable) * outChannels;
					for (size_t i = 0; i < totalSamples; ++i) {
						float s = std::max(-1.0f, std::min(1.0f, tempFloat[i]));
						pcm16[i] = static_cast<int16_t>(s * 32767.0f);
					}
				} else {
					std::memset(data, 0,
						    framesAvailable * mixFormat->nBlockAlign);
				}

				renderClient->ReleaseBuffer(framesAvailable, 0);
			}
		}

		cleanup();
#endif
	}

	std::string currentDeviceId_;
	std::atomic<float> volume_{1.0f};
	std::atomic<bool> zeroLatency_{true};
	std::atomic<uint32_t> inSampleRate_{48000};
	std::atomic<bool> running_{false};
	StereoRingBuffer ring_;
	std::thread thread_;
#ifdef _WIN32
	HANDLE stopEvent_ = nullptr;
#endif
};

struct MultiAudioFilterData {
	obs_source_t *context = nullptr;
	std::unique_ptr<DeviceOutputWorker> workers[MAX_OUTPUT_DEVICES];
	uint32_t sampleRate = 48000;
};

const char *multi_audio_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("MultiAudioMonitor");
}

void multi_audio_update(void *data, obs_data_t *settings)
{
	auto *filter = static_cast<MultiAudioFilterData *>(data);
	const bool zeroLatency = obs_data_get_bool(settings, "zero_latency");
	const struct audio_output_info *aoi = audio_output_get_info(obs_get_audio());
	if (aoi && aoi->samples_per_sec > 0) {
		filter->sampleRate = aoi->samples_per_sec;
	}

	for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
		char devKey[32];
		char volKey[32];
		std::snprintf(devKey, sizeof(devKey), "device_%d", i + 1);
		std::snprintf(volKey, sizeof(volKey), "volume_%d", i + 1);

		const char *devId = obs_data_get_string(settings, devKey);
		const double volPct = obs_data_get_double(settings, volKey);
		const float vol = static_cast<float>(volPct / 100.0);

		filter->workers[i]->configure(devId ? devId : "", vol, zeroLatency,
					      filter->sampleRate);
	}
}

void *multi_audio_create(obs_data_t *settings, obs_source_t *source)
{
	auto *filter = new MultiAudioFilterData();
	filter->context = source;
	for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
		filter->workers[i] = std::make_unique<DeviceOutputWorker>();
	}
	multi_audio_update(filter, settings);
	return filter;
}

void multi_audio_destroy(void *data)
{
	auto *filter = static_cast<MultiAudioFilterData *>(data);
	for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
		if (filter->workers[i]) {
			filter->workers[i]->stop();
		}
	}
	delete filter;
}

struct obs_audio_data *multi_audio_filter_audio(void *data, struct obs_audio_data *audio)
{
	if (!audio || audio->frames == 0) {
		return audio;
	}

	auto *filter = static_cast<MultiAudioFilterData *>(data);
	const float *left = reinterpret_cast<const float *>(audio->data[0]);
	const float *right = reinterpret_cast<const float *>(audio->data[1]);

	if (left) {
		for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
			filter->workers[i]->push_audio(left, right, audio->frames);
		}
	}

	return audio;
}

obs_properties_t *multi_audio_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *zlProp = obs_properties_add_bool(
		props, "zero_latency", obs_module_text("ZeroLatencyMode"));
	obs_property_set_long_description(zlProp, obs_module_text("ZeroLatencyMode.Desc"));

	std::vector<AudioDeviceInfo> devices = enumerate_render_devices();

	for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
		char devKey[32];
		char volKey[32];
		char devLabel[128];
		char volLabel[128];

		std::snprintf(devKey, sizeof(devKey), "device_%d", i + 1);
		std::snprintf(volKey, sizeof(volKey), "volume_%d", i + 1);
		std::snprintf(devLabel, sizeof(devLabel), obs_module_text("DeviceSlot"), i + 1);
		std::snprintf(volLabel, sizeof(volLabel), obs_module_text("DeviceVolume"), i + 1);

		obs_property_t *list = obs_properties_add_list(
			props, devKey, devLabel, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
		obs_property_list_add_string(list, obs_module_text("DeviceNone"), "");
		for (const auto &dev : devices) {
			obs_property_list_add_string(list, dev.name.c_str(), dev.id.c_str());
		}

		obs_properties_add_float_slider(props, volKey, volLabel, 0.0, 200.0, 1.0);
	}

	return props;
}

void multi_audio_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, "zero_latency", true);
	for (int i = 0; i < MAX_OUTPUT_DEVICES; ++i) {
		char devKey[32];
		char volKey[32];
		std::snprintf(devKey, sizeof(devKey), "device_%d", i + 1);
		std::snprintf(volKey, sizeof(volKey), "volume_%d", i + 1);
		obs_data_set_default_string(settings, devKey, "");
		obs_data_set_default_double(settings, volKey, 100.0);
	}
}

} // namespace

void register_multi_audio_filter(void)
{
	struct obs_source_info info = {};
	info.id = "multi_audio_monitor_filter";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = multi_audio_get_name;
	info.create = multi_audio_create;
	info.destroy = multi_audio_destroy;
	info.update = multi_audio_update;
	info.get_defaults = multi_audio_defaults;
	info.get_properties = multi_audio_properties;
	info.filter_audio = multi_audio_filter_audio;

	obs_register_source(&info);
}
