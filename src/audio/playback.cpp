#include "audio/playback.hpp"

#include <windows.h>
#include <avrt.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "audio/resampler.hpp"
#include "audio/wasapi.hpp"
#include "core/util.hpp"

namespace max::audio {

Playback::~Playback() { close(); }

bool Playback::start(std::string_view device, std::string& err) {
  if (thread_.joinable()) return true;
  device_ = std::string(device);
  stop_ = false;
  dead_ = false;
  busy_ = false;
  {
    std::lock_guard lk(mu_);
    pending_.clear();  // whatever a lost device never took
  }
  start_state_ = 0;
  thread_ = std::thread([this] { run(); });
  while (start_state_.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (start_state_.load() == 2) {
    err = start_error_;
    thread_.join();
    return false;
  }
  return true;
}

void Playback::close() {
  stop_ = true;
  if (void* e = event_.load()) SetEvent(static_cast<HANDLE>(e));
  if (thread_.joinable()) thread_.join();
}

void Playback::play(const std::vector<float>& mono, int sample_rate) {
  if (!thread_.joinable() || device_rate_ == 0) return;
  std::vector<float> conv;
  Resampler rs(static_cast<double>(sample_rate), static_cast<double>(device_rate_));
  rs.process(mono.data(), mono.size(), conv);
  std::lock_guard lk(mu_);
  for (float s : conv)
    for (int c = 0; c < device_channels_; ++c) pending_.push_back(s);
  busy_ = true;
}

void Playback::play_s16(const int16_t* samples, size_t n, int sample_rate) {
  std::vector<float> f(n);
  for (size_t i = 0; i < n; ++i) f[i] = static_cast<float>(samples[i]) / 32768.0f;
  play(f, sample_rate);
}

void Playback::stop_now() {
  {
    std::lock_guard lk(mu_);
    pending_.clear();
  }
  flush_ = true;
  if (void* e = event_.load()) SetEvent(static_cast<HANDLE>(e));
}

bool Playback::wait_idle(double timeout_s) {
  auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_s);
  while (busy_.load()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

void Playback::run() {
  ComScope com;
  ComPtr<IMMDevice> dev;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioRenderClient> render;
  WAVEFORMATEX* mix = nullptr;
  HANDLE event = nullptr;
  auto fail = [&](const std::string& why) {
    start_error_ = why;
    start_state_ = 2;
    if (mix) CoTaskMemFree(mix);
    if (event) CloseHandle(event);
  };
  if (FAILED(com.hr)) return fail("COM initialisation failed");
  std::string err;
  if (!open_endpoint(false, device_, dev, err)) return fail(err);
  HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void());
  if (FAILED(hr)) return fail("cannot activate the output device: " + hresult_text(hr));
  hr = client->GetMixFormat(&mix);
  if (FAILED(hr)) return fail("cannot read the device format: " + hresult_text(hr));
  const SampleFormat fmt = describe(mix);
  if (!(fmt.is_float && fmt.bits == 32)) return fail("the output device mix format is not 32-bit float");
  event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1'000'000, 0, mix, nullptr);
  if (FAILED(hr)) return fail("cannot open the output device: " + hresult_text(hr));
  hr = client->SetEventHandle(event);
  if (FAILED(hr)) return fail("cannot set the render event: " + hresult_text(hr));
  UINT32 buffer_frames = 0;
  client->GetBufferSize(&buffer_frames);
  hr = client->GetService(__uuidof(IAudioRenderClient), render.put_void());
  if (FAILED(hr)) return fail("cannot get the render service: " + hresult_text(hr));
  device_rate_ = fmt.sample_rate;
  device_channels_ = fmt.channels;
  event_ = event;
  // Pre-fill with silence, then start.
  {
    BYTE* b = nullptr;
    if (SUCCEEDED(render->GetBuffer(buffer_frames, &b))) render->ReleaseBuffer(buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
  }
  hr = client->Start();
  if (FAILED(hr)) return fail("cannot start playback: " + hresult_text(hr));
  start_state_ = 1;

  DWORD task = 0;
  HANDLE mm = AvSetMmThreadCharacteristicsW(L"Audio", &task);
  const size_t ch = static_cast<size_t>(fmt.channels);
  uint64_t last_total = 0, real_frames = 0;
  bool flushed = false;
  while (!stop_.load()) {
    WaitForSingleObject(event, 100);
    if (stop_.load()) break;
    if (flush_.exchange(false)) {
      client->Stop();
      client->Reset();
      {
        BYTE* b = nullptr;
        if (SUCCEEDED(render->GetBuffer(buffer_frames, &b))) render->ReleaseBuffer(buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
      }
      client->Start();
      last_total = buffer_frames;
      flushed = true;
    }
    UINT32 padding = 0;
    if (FAILED(client->GetCurrentPadding(&padding))) break;
    // Real (non-silence) frames still inside the device buffer, estimated from how much has been consumed.
    if (last_total >= padding) real_frames -= std::min<uint64_t>(real_frames, last_total - padding);
    if (flushed) real_frames = 0;
    flushed = false;
    const UINT32 room = buffer_frames - padding;
    if (room > 0) {
      BYTE* data = nullptr;
      if (FAILED(render->GetBuffer(room, &data))) break;
      float* out = reinterpret_cast<float*>(data);
      std::lock_guard lk(mu_);
      const size_t queued_frames = pending_.size() / ch;
      const size_t take = std::min<size_t>(queued_frames, room);
      for (size_t i = 0; i < take * ch; ++i) out[i] = pending_[i];
      pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(take * ch));
      if (take < room) std::memset(out + take * ch, 0, (room - take) * ch * sizeof(float));
      render->ReleaseBuffer(room, 0);
      real_frames += take;
      last_total = padding + room;
      busy_ = !pending_.empty() || real_frames > 0;
    } else {
      last_total = padding;
      std::lock_guard lk(mu_);
      busy_ = !pending_.empty() || real_frames > 0;
    }
  }
  if (!stop_.load()) dead_ = true;  // the device went away under us: writers must not wait for a queue nobody drains
  client->Stop();
  if (mm) AvRevertMmThreadCharacteristics(mm);
  event_ = nullptr;
  CoTaskMemFree(mix);
  CloseHandle(event);
  busy_ = false;
}

}  // namespace max::audio
