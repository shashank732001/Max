#include "tts/sapi_voice.hpp"

#include <windows.h>
#pragma warning(push)
#pragma warning(disable : 4996 4458 4100 4189)
#include <sapi.h>
#pragma warning(pop)

#include <algorithm>
#include <chrono>
#include <cstring>

#include "audio/wasapi.hpp"  // ComPtr, ComScope
#include "core/log.hpp"
#include "core/text.hpp"
#include "core/util.hpp"

namespace max::tts {

using audio::ComPtr;
using audio::ComScope;

namespace {

constexpr int kRenderRate = 22050;  // SAFT22kHz16BitMono, like the Python version

bool create_voice(ComPtr<ISpVoice>& voice, const std::string& wanted, int rate, int volume) {
  if (FAILED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, voice.put_void()))) return false;
  if (!wanted.empty()) {
    const std::wstring want = text::lower(widen(wanted));
    ComPtr<ISpObjectTokenCategory> cat;
    ComPtr<IEnumSpObjectTokens> en;
    if (SUCCEEDED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_ISpObjectTokenCategory, cat.put_void())) &&
        SUCCEEDED(cat->SetId(SPCAT_VOICES, FALSE)) && SUCCEEDED(cat->EnumTokens(nullptr, nullptr, en.put()))) {
      for (;;) {
        ComPtr<ISpObjectToken> tok;
        ULONG got = 0;
        if (en->Next(1, tok.put(), &got) != S_OK || got == 0) break;
        LPWSTR desc = nullptr;
        if (SUCCEEDED(tok->GetStringValue(nullptr, &desc)) && desc) {
          const bool match = text::lower(std::wstring(desc)).find(want) != std::wstring::npos;
          CoTaskMemFree(desc);
          if (match) {
            voice->SetVoice(tok.get());
            break;
          }
        }
      }
    }
  }
  voice->SetRate(std::clamp(rate, -10, 10));
  voice->SetVolume(static_cast<USHORT>(std::clamp(volume, 0, 100)));
  return true;
}

/// Wait for an asynchronous Speak; purge it if `stop` becomes true.  Returns false when stopped.
bool wait_done(ISpVoice* voice, const std::atomic<bool>& stop) {
  const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(180);
  for (;;) {
    if (voice->WaitUntilDone(20) == S_OK) return true;
    if (stop.load() || std::chrono::steady_clock::now() > limit) {
      voice->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK | SPF_IS_NOT_XML, nullptr);
      voice->WaitUntilDone(500);
      return false;
    }
  }
}

}  // namespace

std::optional<OfflineRender> SapiVoice::render(std::string_view text, const std::atomic<bool>& stop) {
  ComScope com;
  if (FAILED(com.hr)) return std::nullopt;
  ComPtr<ISpVoice> voice;
  if (!create_voice(voice, voice_, rate_, volume_)) return std::nullopt;
  ComPtr<IStream> mem;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem.put()))) return std::nullopt;
  ComPtr<ISpStream> sp;
  if (FAILED(CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_ALL, IID_ISpStream, sp.put_void()))) return std::nullopt;
  WAVEFORMATEX wfx{};
  wfx.wFormatTag = WAVE_FORMAT_PCM;
  wfx.nChannels = 1;
  wfx.nSamplesPerSec = kRenderRate;
  wfx.wBitsPerSample = 16;
  wfx.nBlockAlign = 2;
  wfx.nAvgBytesPerSec = kRenderRate * 2;
  if (FAILED(sp->SetBaseStream(mem.get(), SPDFID_WaveFormatEx, &wfx))) return std::nullopt;
  if (FAILED(voice->SetOutput(sp.get(), TRUE))) return std::nullopt;
  const std::wstring w = widen(text);
  if (FAILED(voice->Speak(w.c_str(), SPF_ASYNC | SPF_IS_NOT_XML, nullptr))) return std::nullopt;
  if (!wait_done(voice.get(), stop)) return std::nullopt;
  STATSTG st{};
  if (FAILED(mem->Stat(&st, STATFLAG_NONAME))) return std::nullopt;
  HGLOBAL h = nullptr;
  if (FAILED(GetHGlobalFromStream(mem.get(), &h)) || !h) return std::nullopt;
  const SIZE_T total = static_cast<SIZE_T>(st.cbSize.QuadPart);
  const uint8_t* p = static_cast<const uint8_t*>(GlobalLock(h));
  if (!p) return std::nullopt;
  size_t off = 0, len = total;
  if (total >= 12 && std::memcmp(p, "RIFF", 4) == 0) {  // a wave header, if the stream wrote one
    size_t at = 12;
    while (at + 8 <= total) {
      uint32_t sz = 0;
      std::memcpy(&sz, p + at + 4, 4);
      if (std::memcmp(p + at, "data", 4) == 0) {
        off = at + 8;
        len = std::min<size_t>(sz, total - off);
        break;
      }
      at += 8 + sz + (sz & 1);
    }
  }
  OfflineRender r;
  r.rate = kRenderRate;
  r.pcm.resize(len / 2);
  std::memcpy(r.pcm.data(), p + off, r.pcm.size() * 2);
  GlobalUnlock(h);
  if (r.pcm.empty()) return std::nullopt;
  return r;
}

bool SapiVoice::speak_direct(std::string_view text, const std::atomic<bool>& stop) {
  ComScope com;
  if (FAILED(com.hr)) return false;
  ComPtr<ISpVoice> voice;
  if (!create_voice(voice, voice_, rate_, volume_)) return false;
  const std::wstring w = widen(text);
  if (FAILED(voice->Speak(w.c_str(), SPF_ASYNC | SPF_IS_NOT_XML, nullptr))) return false;
  wait_done(voice.get(), stop);
  return true;
}

}  // namespace max::tts
