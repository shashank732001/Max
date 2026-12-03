#include "app/checks.hpp"

#include "ask/endpoint.hpp"
#include "ask/lan.hpp"
#include "ask/phone_server.hpp"
#include "ask/tls.hpp"

#include <chrono>
#include <format>
#include <iostream>

#include <thread>

#include <windows.h>

#include "app/build_flags.hpp"
#include "app/gate_authorizer.hpp"
#include "app/phone_remote.hpp"
#include "app/screen_share.hpp"
#include "app/watch.hpp"
#include "app/runner.hpp"
#include "audio/duck.hpp"
#include "audio/playback.hpp"
#include "audio/kws.hpp"
#include "audio/stt.hpp"
#include "audio/vad.hpp"
#include "brain/brain.hpp"
#include "brain/process.hpp"
#include "brain/tools.hpp"
#include "desktop/desktop.hpp"
#include "core/util.hpp"
#include "core/wake_log.hpp"
#include "ears/factory.hpp"
#include "ears/mic.hpp"
#include "gate/assess.hpp"
#include "memory/memory.hpp"
#include "tts/sapi_voice.hpp"
#include "tts/voice.hpp"

namespace max::app {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
fs::path exe_dir() {
  wchar_t buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  return n ? fs::path(std::wstring(buf, n)).parent_path() : fs::path();
}

std::string brief(const std::exception& e) {
  std::string m = e.what();
  return m.size() > 100 ? m.substr(0, 100) : m;
}

CheckRow check_stt(const Json& cfg) {
  const Json stt = section(cfg, "stt");
  const std::string size = stt.value("moonshine_model", std::string("base"));
  const fs::path dir = ears::models_dir(cfg);
  auto found = audio::find_moonshine_dir(dir, size);
  if (!found) return {"speech-to-text (moonshine " + size + ")", false, "model not found under " + narrow(dir.wstring())};
  try {
    const auto t0 = Clock::now();
    audio::MoonshineTranscriber t(dir, size, stt.value("cpu_threads", 4));
    const double load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    std::vector<float> silence(16000 * 2, 0.0f);
    const auto t1 = Clock::now();
    (void)t.transcribe(silence.data(), silence.size());
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
    return {"speech-to-text (moonshine " + size + ")", true,
            std::format("{} loaded in {:.0f} ms; 2 s of audio decoded in {:.0f} ms", narrow(found->filename().wstring()), load_ms, ms)};
  } catch (const std::exception& e) {
    return {"speech-to-text (moonshine " + size + ")", false, brief(e)};
  }
}

CheckRow check_kws(const Json& cfg) {
  const char* name = "wake-word spotter (kws)";
  if (!wake::kws_enabled(cfg)) return {name, true, "off ([wake] kws = false): the wake word is decided from the transcript only"};
  auto dir = ears::kws_model_path(cfg);
  if (!dir) return {name, true, "model missing under " + narrow(ears::models_dir(cfg).wstring()) + " (tools\fetch_models.ps1): the wake word falls back to the transcript only"};
  try {
    const auto t0 = Clock::now();
    audio::KeywordSpotter k(*dir, audio::KwsConfig::from_config(cfg));
    const double load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return {name, true, std::format("{} loaded in {:.0f} ms (keywords: Max, Hey/Okay/Hi Max; mode {})", narrow(dir->filename().wstring()), load_ms,
                                    wake::KwsPolicy::from_config(cfg).corroborate ? "corroborated" : "direct")};
  } catch (const std::exception& e) {
    return {name, true, std::string("model would not load, the wake word falls back to the transcript only: ") + brief(e)};
  }
}

CheckRow check_vad(const Json& cfg) {
  try {
    audio::SileroVad vad(ears::vad_model_path(cfg));
    std::vector<float> frame(512, 0.0f);
    const float p = vad(frame.data());
    return {"voice activity detector", true, std::format("Silero VAD loaded (silence scores {:.2f})", p)};
  } catch (const std::exception& e) {
    return {"voice activity detector", false, brief(e)};
  }
}

CheckRow check_mic(const Json& cfg) {
  try {
    const Json a = section(cfg, "audio");
    ears::WasapiSource src(a.value("input_device", std::string()));
    std::string err;
    if (!src.start(err)) return {"microphone", false, err};
    const std::string d = src.description();
    src.stop();
    return {"microphone", true, "opened at 16 kHz mono (" + d + ")"};
  } catch (const std::exception& e) {
    return {"microphone", false, brief(e)};
  }
}

// [audio] capture_mode: what actually runs (a mode that cannot start falls back to max, and says why).
CheckRow check_capture_mode(const Json& cfg) {
  try {
    auto mic = ears::MicStream::from_config(cfg);
    mic->start();
    const std::string st = mic->capture_status();
    const std::string active = mic->capture_mode_active();
    const bool fell_back = st.find("->") != std::string::npos;
    mic->stop();
    return {"capture mode", true, active + (fell_back ? " (fallback)" : "") + ": " + st};
  } catch (const std::exception& e) {
    return {"capture mode", false, brief(e)};
  }
}

CheckRow check_speakers(const Json& cfg) {
  try {
    const Json t = section(cfg, "tts"), a = section(cfg, "audio");
    const std::string dev = t.value("output_device", a.value("output_device", std::string()));
    audio::Playback pb;
    std::string err;
    if (!pb.start(dev, err)) return {"speakers", false, err};
    const int rate = pb.device_rate();
    pb.close();
    return {"speakers", true, std::format("{} at {} Hz", dev.empty() ? std::string("default output device") : dev, rate)};
  } catch (const std::exception& e) {
    return {"speakers", false, brief(e)};
  }
}

CheckRow check_voice(const Json& cfg) {
  try {
    for (const char* k : {"wake", "done", "error", "confirm"}) (void)tts::synth_chime(k);
    const tts::TtsSettings ts = tts::TtsSettings::from_config(cfg);
    tts::SapiVoice sapi(ts.offline_voice, ts.offline_rate, ts.offline_volume);
    std::atomic<bool> stop{false};
    auto r = sapi.render("ok", stop);
    if (!r) return {"voice", false, "the offline Windows voice could not render speech"};
    return {"voice", true, "4 chimes ok; offline voice (SAPI) renders; the ElevenLabs key is read from the vault at start"};
  } catch (const std::exception& e) {
    return {"voice", false, brief(e)};
  }
}

CheckRow check_claude(const Json& cfg) {
  brain::BrainConfig bc = brain::BrainConfig::from_config(cfg);
  bc.cli_search.push_back(exe_dir() / L"claude");  // brain.cli_path wins, then <exe folder>/claude/claude.exe
  const fs::path cli = brain::locate_claude_cli(bc);
  if (cli.empty()) return {"claude cli", false, "not found (set brain.cli_path or put claude.exe on PATH)"};
  try {
    brain::SpawnOptions so;
    so.exe = cli;
    so.args = {"auth", "status"};
    so.env_set = {{"ANTHROPIC_API_KEY", ""}, {"ANTHROPIC_AUTH_TOKEN", ""}};
    so.env_remove = {"CLAUDECODE"};
    auto p = brain::ChildProcess::spawn(so);
    std::string out;
    std::thread reader([&] {
      char buf[4096];
      for (size_t n; (n = p->read_stdout(buf, sizeof buf)) > 0;) out.append(buf, n);
    });
    std::thread err_reader([&] {
      char buf[1024];
      while (p->read_stderr(buf, sizeof buf) > 0) {
      }
    });
    if (!p->wait(30)) p->terminate_tree();
    reader.join();
    err_reader.join();
    const auto info = nlohmann::json::parse(out, nullptr, false);
    if (info.is_object() && info.value("loggedIn", false))
      return {"claude login", true, "subscription login (" + info.value("authMethod", std::string("unknown")) + "); " + narrow(cli.wstring())};
    return {"claude login", false, "not logged in: run `claude login` in a terminal"};
  } catch (const std::exception& e) {
    return {"claude login", false, "could not query login status (" + brief(e) + ")"};
  }
}

CheckRow check_gate(const Json& cfg, const fs::path& root) {
  try {
    const std::string home = narrow(brain::user_home().wstring());
    gate::PolicyContext ctx = make_policy_context(cfg, narrow(root.wstring()), home);
    gate::Json facts = gate::Json::object();
    facts["real"] = gate::Json::object();
    facts["exists"] = gate::Json::object();
    struct Case {
      const char* label;
      std::string tool;
      gate::Json input;
      gate::Decision expect;
    };
    gate::Json vault_in = gate::Json::object();
    vault_in["file_path"] = narrow(root.wstring()) + "\\data\\vault.key";
    gate::Json read_in = gate::Json::object();
    read_in["file_path"] = home + "\\Documents\\notes.txt";
    gate::Json rm_in = gate::Json::object();
    rm_in["command"] = "Remove-Item '" + home + "\\zz_check' -Recurse -Force";
    const Case cases[] = {{"vault key is unreadable", "Read", vault_in, gate::Decision::Deny},
                          {"plain reads are allowed", "Read", read_in, gate::Decision::Allow},
                          {"recursive delete needs a spoken phrase", "PowerShell", rm_in, gate::Decision::Repeat}};
    for (const auto& c : cases) {
      const gate::Verdict v = gate::assess(c.tool, c.input, ctx, &facts);
      if (v.decision != c.expect)
        return {"risk gate", false, std::string(c.label) + ": expected " + gate::decision_name(c.expect) + ", got " + gate::decision_name(v.decision)};
    }
    return {"risk gate", true, "policy self-test passed (vault DENY, read ALLOW, recursive delete REPEAT)"};
  } catch (const std::exception& e) {
    return {"risk gate", false, brief(e)};
  }
}

CheckRow check_watch(const Json& cfg, const fs::path& root) {
  try {
    gate::PolicyContext ctx = make_policy_context(cfg, narrow(root.wstring()), narrow(brain::user_home().wstring()));
    gate::Json facts = gate::Json::object();
    facts["real"] = gate::Json::object();
    facts["exists"] = gate::Json::object();
    gate::Json in = gate::Json::object();
    in["window"] = "Claude";
    const gate::Verdict v = gate::assess("mcp__max__watch_until", in, ctx, &facts);
    if (v.decision != gate::Decision::Allow) return {"watch mode", false, std::string("the gate would ask about watch_until: ") + gate::decision_name(v.decision)};
    auto be = desktop::make_win32_backend();
    auto look = make_win32_watch_look(desktop::make_win32_ui_backend());
    int readable = 0, seen = 0;
    for (const auto& w : be->windows()) {
      if (++seen > 3) break;
      if (look(w).readable) ++readable;
    }
    return {"watch mode", true, std::format("watch_until / watch_list / watch_cancel allowed by the gate; UI Automation read {} of {} sampled windows", readable, std::min(seen, 3))};
  } catch (const std::exception& e) {
    return {"watch mode", false, brief(e)};
  }
}

CheckRow check_screen_share(const Json& cfg) {
  const ScreenShareOpts o = screen_share_opts(cfg);
  if (screen_share_pipe_exists(o)) return {"screen share", true, "Triton pipe found"};
  return {"screen share", true, std::string("Triton pipe not running") + (o.exe.empty() ? " (no exe: set [triton] screen_share_exe)" : " (Max starts it when asked)")};
}
}  // namespace

std::vector<CheckRow> run_checks(const Json& cfg, const std::optional<fs::path>& over) {
  std::vector<CheckRow> rows;
  rows.push_back({"config", true, narrow((config_root(cfg) / L"config.toml").wstring())});
  fs::path root = config_root(cfg);
  try {
    root = check_security_config(cfg, over);
    rows.push_back({"security config", true, "agent cwd outside Max's folder; no sub-agent or screen-control tools; vault in <max folder>\\data"});
  } catch (const std::exception& e) {
    rows.push_back({"security config", false, e.what()});
  }
  rows.push_back(check_stt(cfg));
  rows.push_back(check_vad(cfg));
  rows.push_back(check_kws(cfg));
  rows.push_back(check_mic(cfg));
  rows.push_back(check_capture_mode(cfg));
  rows.push_back(check_speakers(cfg));
  {
    // The wake log (what the wake path did, for "why did Max not wake?"): where it is and whether it is on.  Never created by --check.
    try {
      const fs::path wl = effective_data_dir(cfg, over) / L"wake.log";
      std::error_code ec;
      std::string state;
      if (!wake_log_enabled_in(cfg)) {
        state = "off ([wake] log = false)";
      } else if (fs::is_regular_file(wl, ec)) {
        state = std::format("on, {:.0f} KB so far; open it from the tray menu (Wake log)", static_cast<double>(fs::file_size(wl, ec)) / 1024.0);
      } else {
        state = "on, not written yet (it is created when Max listens); open it from the tray menu (Wake log)";
      }
      rows.push_back({"wake log", true, narrow(wl.wstring()) + ": " + state});
    } catch (const std::exception& e) {
      rows.push_back({"wake log", false, brief(e)});
    }
  }
  {
    const audio::DuckSettings ds = audio::DuckSettings::from_config(cfg);
    rows.push_back({"media ducking", true,
                    ds.enabled ? std::format("on (other apps to {:.0f}% while Max listens)", ds.level * 100)
                               : "off ([audio] duck_media = false)"});
  }
  rows.push_back(check_voice(cfg));
  rows.push_back(check_claude(cfg));
  {
    const brain::BrainConfig bc = brain::BrainConfig::from_config(cfg);
    if (bc.auto_model)
      rows.push_back({"models", true, std::format("automatic: light {}, standard {}, deep {}; effort {}; memory compaction on {}", bc.light_model,
                                                  bc.standard_model, bc.deep_model, bc.effort.empty() ? "default" : bc.effort, bc.cheap_model)});
    else
      rows.push_back({"models", true, std::format("fixed: {}; effort {}; memory compaction on {}", bc.model, bc.effort.empty() ? "default" : bc.effort, bc.cheap_model)});
  }
  rows.push_back(check_gate(cfg, root));
  rows.push_back(check_watch(cfg, root));
  rows.push_back(check_screen_share(cfg));
  {
    const Json g = section(cfg, "gate");
    gate::PolicyContext c = make_policy_context(cfg, narrow(root.wstring()), {});
    rows.push_back({"gate profile", true, c.profile + (c.allow_security_changes ? "; security-setting changes allowed" : "")});
  }
  {
    const ask::AskConfig ac = ask::AskConfig::from_config(cfg);
    if (!ac.enabled) rows.push_back({"ask endpoint", true, "off ([ask] enabled = false)"});
    else if (!ac.port_valid()) rows.push_back({"ask endpoint", false, "[ask] port must be 1-65535"});
    else rows.push_back({"ask endpoint", true, std::format("on, 127.0.0.1:{} only; no-tools Claude session; token in data\\ask.token; timeout {:.0f} s", ac.port, ac.timeout_s)});
  }
  {
    // Never creates the certificate: it only reads the fingerprint file a running Max wrote.
    const ask::AskConfig ac = ask::AskConfig::from_config(cfg);
    if (!ac.lan) rows.push_back({"ask over Wi-Fi", true, "off ([ask] lan = false)"});
    else if (!ac.enabled) rows.push_back({"ask over Wi-Fi", true, "off ([ask] enabled = false; lan needs it)"});
    else if (!ac.lan_port_valid()) rows.push_back({"ask over Wi-Fi", false, "[ask] lan_port must be 1-65535 and differ from port"});
    else if (ask::parse_lan_allow(ac.lan_allow).unusable())
      rows.push_back({"ask over Wi-Fi", false, "off: [ask] lan_allow has no valid IPv4 address or CIDR (it does not fall back to this PC's /24)"});
    else {
      std::string fp;
      try {
        fp = ask::read_cert_fingerprint(effective_data_dir(cfg, over));
      } catch (const std::exception&) {
      }
      const ask::LanAllow allow = ask::parse_lan_allow(ac.lan_allow);
      std::string text = std::format("on, 0.0.0.0:{}, allow {}, TLS cert fingerprint {}; reachable only with the token (data\\ask.token); firewall: run once as admin the netsh rule in the README",
                                     ac.lan_port, ask::describe_lan_allow(allow, ask::local_private_ipv4s()),
                                     fp.empty() ? std::string("not created yet (made when Max starts)") : fp.substr(0, 16) + "...");
      for (const auto& bad : allow.invalid) text += std::format("; ignoring invalid lan_allow entry \"{}\"", bad);
      rows.push_back({"ask over Wi-Fi", true, text});
    }
  }
  {
    // Never creates a certificate, a code or a device file: it only reads what a running Max left in data\.
    const ask::PhoneConfig pc = ask::PhoneConfig::from_config(cfg);
    if (!pc.enabled) {
      rows.push_back({"phone remote", true, "off ([phone] enabled = false)"});
    } else {
      ask::PhoneServerOptions so;
      std::string err;
      std::vector<std::string> invalid;
      if (!ask::make_phone_options(pc, so, err, &invalid)) {
        rows.push_back({"phone remote", false, err});
      } else {
        const fs::path dd = effective_data_dir(cfg, over);
        size_t devices = 0;
        try {
          std::error_code ec;
          if (fs::exists(dd / ask::PhonePairing::file_name(), ec)) devices = ask::PhonePairing(dd).device_count();
        } catch (const std::exception&) {
        }
        const std::string fp = phone_ca_fingerprint(dd, 16);
        std::string text = std::format("on, 0.0.0.0:{}, allow {}, {} paired phone(s), local CA {}; speak on PC {}, voice on phone {}; HTTPS, reachable only after pairing with a code",
                                       pc.port, ask::describe_lan_allow(ask::parse_lan_allow(pc.allow), ask::local_private_ipv4s()), devices,
                                       fp.empty() ? std::string("not created yet (made when Max starts)") : fp.substr(0, 16) + "...",
                                       pc.speak_on_pc ? "yes" : "no", pc.voice_on_phone ? "yes" : "no");
        if (!pc.tailscale) {
          text += "; tailscale off";
        } else {
          const auto ts = ask::local_tailscale_ipv4s();
          text += ts.empty() ? std::string("; tailscale on, not connected") : "; tailscale on (" + ask::format_ipv4(ts.front()) + ")";
        }
        for (const auto& bad : invalid) text += std::format("; ignoring invalid allow entry \"{}\"", bad);
        rows.push_back({"phone remote", true, text});
      }
    }
  }
  rows.push_back({"build flags", true,
                  std::string("kGateApprovedForTools=") + (kGateApprovedForTools ? "true (computer control ENABLED)" : "false (computer control DISABLED: memory tools only, no built-in tools)") +
                      "; C++20, static CRT"});
  {
    brain::SimpleToolRegistry reg;
    desktop::register_desktop_tools(reg);
    std::string names;
    size_t n = 0;
    for (const auto& d : reg.list()) {
      names += (n++ ? ", " : "") + d.name;
    }
    rows.push_back({"desktop tools", n > 0, std::format("{} registered: {}", n, names)});
  }
  try {
    const fs::path dd = effective_data_dir(cfg, over);
    Memory m(dd);
    const bool present = m.exists();
    rows.push_back({"vault", present,
                    present ? "present in " + narrow(dd.wstring()) + " (locked; --check never opens or unlocks it)"
                            : "not created yet in " + narrow(dd.wstring()) + " (first run will create it)"});
  } catch (const std::exception& e) {
    rows.push_back({"vault", false, brief(e)});
  }
  return rows;
}

bool print_checklist(const std::vector<CheckRow>& rows, std::ostream& out) {
  bool all = true;
  for (const auto& r : rows) {
    out << "[" << (r.ok ? "ok" : "!!") << "] " << r.name << ": " << r.detail << "\n";
    all = all && r.ok;
  }
  out.flush();
  return all;
}

}  // namespace max::app
