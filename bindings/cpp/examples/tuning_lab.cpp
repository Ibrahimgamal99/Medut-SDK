/**
 * tuning_lab.cpp — call a number (an echo test such as *43 by default) and
 * change audio, network and codec settings while the call is up, to hear and
 * measure what each one does.
 *
 *   MEDUT_PASS=secret ./tuning_lab --server wss://pbx:443/ws --user sip:100@pbx
 *   ./tuning_lab --server udp://pbx:5060 --user sip:100@pbx   (asks for the password)
 *
 * Type `help` at the prompt.  Three kinds of setting:
 *
 *   live     apply to the call that is up, at once
 *            (bitrate, adaptive, aec, supp, ns, agc, mic, spk, dscp, mute)
 *   next     the jitter buffer: applies from the next call (`redial`)
 *   restart  codec and framing (ptime, app, fec, dtx, cbr, complexity,
 *            opusbr, loss): queued, then `apply` restarts the stack with
 *            them, re-registers and redials
 *
 * `probe` measures the round trip of an echo test: it sends tone bursts
 * instead of the microphone and times their echo, so it only means
 * something once the PBX is echoing (FreePBX's *43 plays a ~24 s prompt
 * first).  The figure covers everything but the sound card: framing, codec
 * lookahead, both network legs, the PBX, the jitter and playout buffers.
 *
 * Build: bindings/cpp/build.sh  (builds every example in this directory)
 */

#include "medut.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <termios.h>
#include <unistd.h>

using namespace std::chrono_literals;

// ── Settings ───────────────────────────────────────────────────────────────

struct Settings {
    // restart
    uint32_t ptime      = 20;
    medut_opus_application_t app = MEDUT_OPUS_APP_VOIP;
    bool     fec        = true;
    bool     dtx        = false;
    bool     cbr        = false;
    int      complexity = -1;      // -1 = SDK default
    int      opus_br    = 0;       // 0 = SDK default
    uint32_t loss_pct   = 0;       // 0 = adaptive FEC sizing
    // next call
    bool     jb_fixed   = false;
    uint32_t jb_min     = 0;       // 0 = SDK default (adaptive 40 / fixed 100)
    uint32_t jb_max     = 0;       // 0 = SDK default (adaptive 400 / fixed 200)
    // live
    bool     adaptive   = true;
    uint32_t ad_min     = 0, ad_max = 0;
    // WebRTC AEC3 + spectral NS where the build has it (desktop Linux with
    // webrtc-audio-processing); the SDK falls back to its suppressor if not.
    medut_aec_mode_t aec = MEDUT_AEC_WEBRTC;   // restart
    bool     aec_on     = true;
    float    supp       = 1.0f;
    bool     ns         = true;
    bool     agc        = false;
    float    mic_db     = 0, spk_db = 0;
    int      dscp       = 46;
    uint32_t bitrate    = 0;       // per-call override; 0 = automatic
    bool     muted      = false;
};

static const char* app_name(medut_opus_application_t a) {
    switch (a) {
    case MEDUT_OPUS_APP_AUDIO:               return "audio";
    case MEDUT_OPUS_APP_RESTRICTED_LOWDELAY: return "lowdelay";
    default:                                   return "voip";
    }
}

static const char* onoff(bool b) { return b ? "on" : "off"; }

static const char* aec_name(medut_aec_mode_t m) {
    return m == MEDUT_AEC_WEBRTC ? "webrtc" : m == MEDUT_AEC_SUPPRESSOR ? "suppressor" : "off";
}

// ── State shared with the SDK's event thread ───────────────────────────────

static std::mutex              g_mtx;
static medut_call_handle_t   g_call   = nullptr;   // current call, or null
static std::atomic<bool>       g_registered{false};
static std::atomic<bool>       g_in_call{false};
static std::atomic<int>        g_watch_s{5};      // stats line every 5 s in a call
static std::atomic<int>        g_call_state{-1};  // last MEDUT_CALL_*, -1 = none
static std::chrono::steady_clock::time_point g_est_at;  // under g_mtx
static std::atomic<bool>       g_probe_busy{false};

static void say(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_mtx);
    std::printf("\r%s\n> ", s.c_str());
    std::fflush(stdout);
}

static std::string stats_line(const medut_ev_media_stats_t& s) {
    char b[512];
    std::snprintf(b, sizeof b,
        "%s %uHz | RTT %.0fms jit %.1fms | loss tx %.1f%% rx %.1f%% | "
        "JB %ums | PLC %u (%.1f%%) FEC %s%s rec %u | MOS LQ %.2f CQ %.2f | "
        "%u/%u kbps",
        s.codec_name ? s.codec_name : "?", s.codec_sample_rate,
        s.rtt_ms, s.jitter_ms, s.loss_pct, s.loss_pct_rx,
        s.jitter_buffer_ms, s.plc_frames, s.plc_ratio * 100.0f,
        s.fec_active ? "on " : "off",
        s.fec_active ? (std::to_string(s.fec_level_pct) + "%").c_str() : "",
        s.fec_recovered, s.mos_lq_rx, s.mos_cq_rx,
        s.bandwidth_kbps_tx, s.bandwidth_kbps_rx);
    return b;
}

static void on_event(const medut_event_t& ev) {
    switch (ev.type) {
    case MEDUT_EV_REG_STATE: {
        bool reg = ev.u.reg.state == MEDUT_REG_REGISTERED;
        if (reg != g_registered.exchange(reg))
            say(reg ? "[reg] registered" : "[reg] not registered");
        break;
    }
    case MEDUT_EV_CALL_STATE: {
        auto st = ev.u.call_state.state;
        g_call_state = (int)st;
        if (st == MEDUT_CALL_ESTABLISHED) {
            { std::lock_guard<std::mutex> lk(g_mtx); g_est_at = std::chrono::steady_clock::now(); }
            g_in_call = true;
            say("[call] established — talk, or type commands");
        } else if (st == MEDUT_CALL_ENDED || st == MEDUT_CALL_FAILED) {
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                if (g_call == ev.u.call_state.call) g_call = nullptr;
            }
            g_in_call = false;
            say(std::string(st == MEDUT_CALL_FAILED ? "[call] failed: "
                                                      : "[call] ended: ") +
                (ev.u.call_state.reason ? ev.u.call_state.reason : ""));
        }
        break;
    }
    case MEDUT_EV_SDP_NEGOTIATION:
        say(std::string("[sdp] ") +
            (ev.u.sdp.negotiated_codec ? ev.u.sdp.negotiated_codec : "?") +
            " / " +
            (ev.u.sdp.negotiated_crypto ? ev.u.sdp.negotiated_crypto : "?"));
        break;
    case MEDUT_EV_MEDIA_STATS: {
        static auto last = std::chrono::steady_clock::time_point{};
        int w = g_watch_s.load();
        auto now = std::chrono::steady_clock::now();
        if (w > 0 && now - last >= std::chrono::seconds(w) - 100ms) {
            last = now;
            say("[stats] " + stats_line(ev.u.stats));
        }
        break;
    }
    case MEDUT_EV_LOG:
        if (std::getenv("V"))
            say(std::string("[log] ") + ev.u.log.message);
        break;
    default:
        break;
    }
}

// ── The stack: built from Settings, torn down and rebuilt on `apply` ───────

struct Lab {
    std::string server, user, pass, target = "*43";
    Settings    cur;      // what the running stack was built with / has now
    Settings    pend;     // edited by commands; restart fields wait for apply
    std::unique_ptr<Medut::SDK>     sdk;
    std::unique_ptr<Medut::Account> acct;

    void start() {
        sdk = std::make_unique<Medut::SDK>();
        auto& c = sdk->config();
        c.server_url           = server.c_str();
        c.log_level            = std::getenv("V") ? 3 : 1;
        c.stats_interval_ms    = 1000;
        c.audio_ptime_ms       = pend.ptime;
        c.opus_application     = pend.app;
        c.opus.fec             = pend.fec;
        c.opus.dtx             = pend.dtx;
        c.opus.cbr             = pend.cbr;
        c.opus.complexity      = pend.complexity;
        if (pend.opus_br) c.opus.bitrate = pend.opus_br;
        c.opus_expected_loss_pct = pend.loss_pct;
        c.jbuf_type            = pend.jb_fixed ? MEDUT_JBUF_FIXED : MEDUT_JBUF_ADAPTIVE;
        c.jitter_buffer_min_ms = pend.jb_min;
        c.jitter_buffer_max_ms = pend.jb_max;
        c.adaptive_bitrate     = pend.adaptive;
        c.adapt_min_bitrate    = pend.ad_min;
        c.adapt_max_bitrate    = pend.ad_max;
        c.aec_mode             = pend.aec_on ? pend.aec : MEDUT_AEC_OFF;
        c.ns                   = pend.ns;
        c.agc                  = pend.agc;
        c.mic_gain_db          = pend.mic_db;
        c.speaker_gain_db      = pend.spk_db;
        c.dscp_rtp             = (uint8_t)pend.dscp;
        sdk->on_event(on_event);
        sdk->init();
        if (pend.aec_on && pend.supp != 1.0f)
            sdk->set_aec_suppression_level(pend.supp);

        medut_account_config_t a{};
        a.uri        = user.c_str();
        a.password   = pass.c_str();
        a.server_url = server.c_str();
        if (server.rfind("ws", 0) == 0) {   // WebRTC endpoint on the PBX side
            a.media_enc    = MEDUT_MEDIA_ENC_DTLS_SRTP;
            a.ice_enabled  = true;
            a.rtcp_mux     = true;
            a.rtcp_mux_set = true;
        }
        acct = std::make_unique<Medut::Account>(sdk->create_account(a));
        acct->register_account();
        cur = pend;
        cur.bitrate = 0;
        cur.muted   = false;
    }

    void stop() {
        hangup();
        for (int i = 0; i < 40 && g_in_call; i++) std::this_thread::sleep_for(50ms);
        acct.reset();
        sdk.reset();            // medut_shutdown()
        g_registered = false;
        g_in_call = false;
        std::lock_guard<std::mutex> lk(g_mtx);
        g_call = nullptr;
    }

    medut_call_handle_t call() {
        std::lock_guard<std::mutex> lk(g_mtx);
        return g_call;
    }

    bool wait_registered(int secs) {
        for (int i = 0; i < secs * 20 && !g_registered; i++)
            std::this_thread::sleep_for(50ms);
        return g_registered;
    }

    void dial(const std::string& to) {
        if (call()) { say("already in a call — `hangup` first"); return; }
        if (!wait_registered(15)) { say("not registered"); return; }
        target = to;
        medut_call_handle_t h = nullptr;
        int rc = medut_call_invite(acct->handle(), to.c_str(), &h);
        if (rc) { say("invite failed: " + std::to_string(rc)); return; }
        { std::lock_guard<std::mutex> lk(g_mtx); g_call = h; }
        // The peer's a=ptime wins: `probe` shows the ptime actually in use.
        say("[call] dialling " + to + " (asking ptime " + std::to_string(cur.ptime) +
            " ms, " + app_name(cur.app) + ")");
    }

    void hangup() {
        if (auto h = call()) medut_call_hangup(h);
    }
};

// ── probe: tone bursts in place of the mic, timed on their echo ────────────

static void probe(Lab& lab, int secs) {
    auto h = lab.call();
    if (!h || !g_in_call) { say("probe needs a call that is up"); return; }
    if (g_probe_busy.exchange(true)) { say("probe already running"); return; }

    std::thread([&lab, secs] {
        auto& sdk = *lab.sdk;
        // The canceller would remove the very echo being timed.
        bool aec = lab.cur.aec_on;
        if (aec) sdk.set_aec_mode(MEDUT_AEC_OFF);
        sdk.use_external_audio(true);

        Medut::SDK::AudioFormat f{};
        for (int i = 0; i < 100 && !sdk.audio_format(f); i++)
            std::this_thread::sleep_for(10ms);
        if (!f.srate) {
            sdk.use_external_audio(false);
            if (aec) sdk.set_aec_mode(lab.cur.aec);
            g_probe_busy = false;
            say("probe: no media");
            return;
        }

        const uint32_t sr = f.srate, ch = f.ch;
        const size_t tick = sr / 100;                 // 10 ms
        const uint64_t period = sr * 12 / 10, blen = sr * 16 / 100;
        const size_t win = sr / 500;                  // 2 ms RMS window
        const double thr = 32768.0 * std::pow(10.0, -22.0 / 20.0);
        std::vector<int16_t> out(tick * ch), in(tick * ch);
        std::vector<double> rtt;
        uint64_t tx = 0, rx = 0, burst_at = 0;
        bool pending = false, quiet = true;
        int sent = 0, missed = 0;
        double acc = 0; size_t accn = 0;
        const uint64_t first = sr / 2, end = (uint64_t)sr * secs;
        auto next = std::chrono::steady_clock::now();

        while (tx < end && g_in_call) {
            for (size_t i = 0; i < tick; i++) {
                uint64_t p = tx + i, k = p >= first ? (p - first) % period : period;
                if (k == 0) { if (pending) missed++; burst_at = p; pending = true; sent++; }
                double s = 0;
                if (k < blen) {
                    double r = sr * 0.005, e = 1;
                    if (k < r) e = 0.5 - 0.5 * std::cos(M_PI * k / r);
                    if (blen - k < r) e = 0.5 - 0.5 * std::cos(M_PI * (blen - k) / r);
                    s = 8000.0 * e * std::sin(2 * M_PI * 700.0 * k / sr);
                }
                for (uint32_t c = 0; c < ch; c++) out[i * ch + c] = (int16_t)s;
            }
            sdk.audio_push(out.data(), out.size());
            tx += tick;
            sdk.audio_pull(in.data(), in.size());
            for (size_t i = 0; i < tick; i++) {
                double v = in[i * ch];
                acc += v * v;
                if (++accn < win) continue;
                double rms = std::sqrt(acc / accn);
                uint64_t at = rx + i;
                acc = 0; accn = 0;
                if (rms < thr / 2) quiet = true;
                else if (rms >= thr && quiet) {
                    quiet = false;
                    if (pending && at > burst_at) {
                        double ms = double(at + 1 - win - burst_at) * 1000.0 / sr;
                        if (ms <= 1000) rtt.push_back(ms); else missed++;
                        pending = false;
                    }
                }
            }
            rx += tick;
            if (pending && rx > burst_at + sr) { missed++; pending = false; }
            next += 10ms;
            std::this_thread::sleep_until(next);
        }

        sdk.use_external_audio(false);
        if (aec) sdk.set_aec_mode(lab.cur.aec);
        g_probe_busy = false;

        if (rtt.empty()) {
            say("probe: no echo heard (" + std::to_string(sent) +
                " bursts) — is the PBX echoing yet?");
            return;
        }
        std::sort(rtt.begin(), rtt.end());
        char b[256];
        std::snprintf(b, sizeof b,
            "[probe] echo round trip median %.0f ms (min %.0f, max %.0f), "
            "%zu/%d heard, %d missed  [ptime %u, %s, JB min %u]",
            rtt[rtt.size() / 2], rtt.front(), rtt.back(), rtt.size(), sent,
            missed, f.ptime, app_name(lab.cur.app), lab.cur.jb_min);
        say(b);
    }).detach();
    say("probe: " + std::to_string(secs) + " s of tone bursts (mic and speaker "
        "off meanwhile)…");
}

// ── Commands ───────────────────────────────────────────────────────────────

static void help() {
    std::puts(R"(
 call [uri]         dial (default *43)          hangup | redial | hold | resume
 mute on|off        dtmf <digits>               quit

 live — the call that is up, at once:
   bitrate <bps>      encoder rate for this call (0 = automatic; turn
                      `adaptive off` first or the controller overrides it)
   adaptive on|off [min max]    link-adaptive bitrate (bps)
   aec on|off   ns on|off   agc on|off   supp <0..1> (suppressor only)
   mic <dB>   spk <dB>   (-20..20)       dscp <0..63>

 next call — then `redial`:
   jb <min> <max>     jitter buffer bounds ms (0 = default)
   jbtype adaptive|fixed

 restart — queued, then `apply` restarts the stack and redials:
   ptime 10|20|40|60   app voip|audio|lowdelay   fec on|off   dtx on|off
   cbr on|off   complexity <0..10|-1>   opusbr <bps|0>   loss <0..100|0>
   aecmode webrtc|suppressor   (webrtc = real echo canceller + spectral NS)

 preset balanced|poor|lowlat   set a group of the above (then `apply`)
 status           registration, call and one stats line
 stats            one stats line         watch <s>   stats every s in a call
                                                     (default 5, 0 = off)
 probe [secs]     time the echo of tone bursts (default 15 s)
 show             current and pending settings
)");
}

static void show(const Lab& lab) {
    auto& c = lab.cur;  auto& p = lab.pend;
    auto mark = [](bool changed) { return changed ? " *" : ""; };
    std::printf(
        " restart: ptime %u%s  app %s%s  fec %s%s  dtx %s%s  cbr %s%s  "
        "complexity %d%s  opusbr %d%s  loss %u%s  aecmode %s%s\n",
        p.ptime, mark(p.ptime != c.ptime), app_name(p.app), mark(p.app != c.app),
        onoff(p.fec), mark(p.fec != c.fec), onoff(p.dtx), mark(p.dtx != c.dtx),
        onoff(p.cbr), mark(p.cbr != c.cbr), p.complexity,
        mark(p.complexity != c.complexity), p.opus_br, mark(p.opus_br != c.opus_br),
        p.loss_pct, mark(p.loss_pct != c.loss_pct), aec_name(p.aec), mark(p.aec != c.aec));
    std::printf(" next:    jb %s %u..%u ms (0 = default)\n",
                p.jb_fixed ? "fixed" : "adaptive", p.jb_min, p.jb_max);
    std::printf(" live:    adaptive %s %u..%u  bitrate %u  aec %s supp %.2f  ns %s  "
                "agc %s  mic %+.1f dB  spk %+.1f dB  dscp %d  mute %s\n",
                onoff(p.adaptive), p.ad_min, p.ad_max, p.bitrate, onoff(p.aec_on),
                p.supp, onoff(p.ns), onoff(p.agc), p.mic_db, p.spk_db, p.dscp,
                onoff(p.muted));
    std::printf(" (* = waiting for `apply`)\n");
}

static const char* call_state_name(int st) {
    switch (st) {
    case -1:                      return "none";
    case MEDUT_CALL_ESTABLISHED: return "established";
    case MEDUT_CALL_ENDED:       return "ended";
    case MEDUT_CALL_FAILED:      return "failed";
    default:                       return "connecting";
    }
}

static void print_stats(medut_call_handle_t h) {
    if (!g_in_call) { std::puts(" call not up yet — no media stats"); return; }
    medut_ev_media_stats_t s{};
    int rc = medut_call_get_stats(h, &s);
    if (rc) std::printf(" no stats yet (code %d) — try again in a second\n", rc);
    else    std::puts((" " + stats_line(s)).c_str());
}

static void status(Lab& lab) {
    auto h = lab.call();
    long secs = 0;
    if (g_in_call) {
        std::lock_guard<std::mutex> lk(g_mtx);
        secs = (long)std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::steady_clock::now() - g_est_at).count();
    }
    std::printf(" registered %s | call %s%s%s", g_registered ? "yes" : "no",
                h ? call_state_name(g_call_state) : "none",
                h ? " to " : "", h ? lab.target.c_str() : "");
    if (g_in_call) std::printf(" for %ld s", secs);
    std::printf(" | watch %d s%s\n", g_watch_s.load(), g_probe_busy ? " | probe running" : "");
    if (h) print_stats(h);
}

static bool parse_on(const std::string& v, bool& out) {
    if (v == "on" || v == "1" || v == "true")   { out = true;  return true; }
    if (v == "off" || v == "0" || v == "false") { out = false; return true; }
    std::puts(" expected on|off");
    return false;
}

static void preset(Lab& lab, const std::string& name) {
    auto& p = lab.pend;
    if (name == "lowlat") {
        p.ptime = 10; p.app = MEDUT_OPUS_APP_RESTRICTED_LOWDELAY;
        p.fec = false; p.dtx = false; p.jb_min = 20; p.jb_max = 120;
    } else if (name == "poor") {
        p.ptime = 40; p.app = MEDUT_OPUS_APP_VOIP;
        p.fec = true; p.dtx = false; p.jb_min = 60; p.jb_max = 400;
        p.adaptive = true;
    } else if (name == "balanced") {
        p.ptime = 20; p.app = MEDUT_OPUS_APP_VOIP;
        p.fec = true; p.dtx = false; p.jb_min = 0; p.jb_max = 0;
        p.adaptive = true;
    } else {
        std::puts(" presets: balanced | poor | lowlat");
        return;
    }
    if (lab.sdk) {
        medut_set_jitter_buffer_type(p.jb_fixed ? MEDUT_JBUF_FIXED : MEDUT_JBUF_ADAPTIVE);
        medut_set_jitter_buffer(p.jb_min, p.jb_max);
        medut_set_adaptive_bitrate(p.adaptive, p.ad_min, p.ad_max);
        lab.cur.adaptive = p.adaptive;
    }
    std::puts(" preset set — `apply` to restart with it");
}

static void apply(Lab& lab) {
    bool redial = lab.call() != nullptr;
    say("[apply] restarting the stack…");
    lab.stop();
    lab.start();
    if (!lab.wait_registered(15)) { say("[apply] not registered"); return; }
    if (redial) lab.dial(lab.target);
}

static bool command(Lab& lab, const std::string& line) {
    std::istringstream is(line);
    std::string cmd, a, b;
    is >> cmd >> a >> b;
    if (cmd.empty()) return true;
    auto& p = lab.pend;
    auto& sdk = *lab.sdk;
    auto h = lab.call();
    auto need_call = [&] { if (!h) std::puts(" no call"); return h != nullptr; };

    try {
        if (cmd == "quit" || cmd == "exit" || cmd == "q") return false;
        else if (cmd == "help" || cmd == "?") help();
        else if (cmd == "show") show(lab);
        else if (cmd == "call") lab.dial(a.empty() ? lab.target : a);
        else if (cmd == "hangup") lab.hangup();
        else if (cmd == "redial") {
            lab.hangup();
            for (int i = 0; i < 40 && lab.call(); i++) std::this_thread::sleep_for(50ms);
            lab.dial(lab.target);
        }
        else if (cmd == "hold")   { if (need_call()) medut_call_hold(h); }
        else if (cmd == "resume") { if (need_call()) medut_call_resume(h); }
        else if (cmd == "dtmf")   { if (need_call()) for (char d : a) medut_call_send_dtmf(h, d); }
        else if (cmd == "mute") {
            if (need_call() && parse_on(a, p.muted)) medut_audio_mute(h, p.muted);
        }

        // live
        else if (cmd == "bitrate") {
            if (!need_call()) return true;
            p.bitrate = (uint32_t)std::stoul(a);
            int rc = medut_call_set_bitrate(h, p.bitrate);
            if (rc) std::printf(" set_bitrate: %d\n", rc);
            if (p.adaptive) std::puts(" note: adaptive is on and will override this");
        }
        else if (cmd == "adaptive") {
            if (!parse_on(a, p.adaptive)) return true;
            if (!b.empty()) { p.ad_min = (uint32_t)std::stoul(b); std::string c; is >> c;
                              if (!c.empty()) p.ad_max = (uint32_t)std::stoul(c); }
            medut_set_adaptive_bitrate(p.adaptive, p.ad_min, p.ad_max);
            lab.cur.adaptive = p.adaptive;
        }
        else if (cmd == "aec") {
            if (!parse_on(a, p.aec_on)) return true;
            int rc = sdk.set_aec_mode(p.aec_on ? lab.cur.aec : MEDUT_AEC_OFF);
            if (rc) std::printf(" set_aec_mode: %d\n", rc);
            lab.cur.aec_on = p.aec_on;
        }
        else if (cmd == "supp") { p.supp = std::stof(a); sdk.set_aec_suppression_level(p.supp); }
        else if (cmd == "ns")  { if (parse_on(a, p.ns))  sdk.set_ns(p.ns); }
        else if (cmd == "agc") { if (parse_on(a, p.agc)) sdk.set_agc(p.agc); }
        else if (cmd == "mic") { p.mic_db = std::stof(a); sdk.set_mic_gain(p.mic_db); }
        else if (cmd == "spk") { p.spk_db = std::stof(a); sdk.set_speaker_gain(p.spk_db); }
        else if (cmd == "dscp") {
            p.dscp = std::stoi(a);
            if (h) medut_call_set_dscp_rtp(h, (uint8_t)p.dscp);
            else std::puts(" applies to the next call");
        }

        // next call
        else if (cmd == "jb") {
            p.jb_min = (uint32_t)std::stoul(a);
            p.jb_max = b.empty() ? p.jb_max : (uint32_t)std::stoul(b);
            sdk.set_jitter_buffer(p.jb_min, p.jb_max);
            lab.cur.jb_min = p.jb_min; lab.cur.jb_max = p.jb_max;
            std::puts(" applies from the next call — `redial`");
        }
        else if (cmd == "jbtype") {
            p.jb_fixed = a == "fixed";
            medut_set_jitter_buffer_type(p.jb_fixed ? MEDUT_JBUF_FIXED : MEDUT_JBUF_ADAPTIVE);
            lab.cur.jb_fixed = p.jb_fixed;
            std::puts(" applies from the next call — `redial`");
        }

        // restart
        else if (cmd == "aecmode") {
            if (a == "webrtc") p.aec = MEDUT_AEC_WEBRTC;
            else if (a == "suppressor") p.aec = MEDUT_AEC_SUPPRESSOR;
            else { std::puts(" aecmode: webrtc | suppressor"); return true; }
            std::puts(" queued — `apply`");
        }
        else if (cmd == "ptime") {
            uint32_t v = (uint32_t)std::stoul(a);
            if (v != 10 && v != 20 && v != 40 && v != 60) std::puts(" ptime: 10, 20, 40 or 60");
            else { p.ptime = v; std::puts(" queued — `apply`"); }
        }
        else if (cmd == "app") {
            if (a == "voip") p.app = MEDUT_OPUS_APP_VOIP;
            else if (a == "audio") p.app = MEDUT_OPUS_APP_AUDIO;
            else if (a == "lowdelay") p.app = MEDUT_OPUS_APP_RESTRICTED_LOWDELAY;
            else { std::puts(" app: voip | audio | lowdelay"); return true; }
            std::puts(" queued — `apply`");
        }
        else if (cmd == "fec") { if (parse_on(a, p.fec)) std::puts(" queued — `apply`"); }
        else if (cmd == "dtx") { if (parse_on(a, p.dtx)) std::puts(" queued — `apply`"); }
        else if (cmd == "cbr") { if (parse_on(a, p.cbr)) std::puts(" queued — `apply`"); }
        else if (cmd == "complexity") { p.complexity = std::stoi(a); std::puts(" queued — `apply`"); }
        else if (cmd == "opusbr") { p.opus_br = std::stoi(a); std::puts(" queued — `apply`"); }
        else if (cmd == "loss") { p.loss_pct = (uint32_t)std::stoul(a); std::puts(" queued — `apply`"); }
        else if (cmd == "preset") preset(lab, a);
        else if (cmd == "apply") apply(lab);

        // observe
        else if (cmd == "stats") {
            if (need_call()) print_stats(h);
        }
        else if (cmd == "status") status(lab);
        else if (cmd == "watch") g_watch_s = a.empty() ? 2 : std::stoi(a);
        else if (cmd == "probe") probe(lab, a.empty() ? 15 : std::max(3, std::stoi(a)));
        else
            std::printf(" unknown command '%s' — `help`\n", cmd.c_str());
    } catch (const std::exception& e) {
        std::printf(" %s: bad value (%s)\n", cmd.c_str(), e.what());
    }
    return true;
}

// ── main ───────────────────────────────────────────────────────────────────

static std::string read_password() {
    std::printf("password: ");
    std::fflush(stdout);
    termios old{};
    bool tty = tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) { termios t = old; t.c_lflag &= ~ECHO; tcsetattr(STDIN_FILENO, TCSANOW, &t); }
    std::string p;
    std::getline(std::cin, p);
    if (tty) tcsetattr(STDIN_FILENO, TCSANOW, &old);
    std::printf("\n");
    return p;
}

int main(int argc, char** argv) {
    Lab lab;
    bool autocall = true;
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (k == "--server") lab.server = val();
        else if (k == "--user") lab.user = val();
        else if (k == "--call") lab.target = val();
        else if (k == "--no-call") autocall = false;
        else if (k == "--ptime") lab.pend.ptime = (uint32_t)std::atoi(val().c_str());
        else if (k == "--preset") preset(lab, val());
        else {
            std::fprintf(stderr,
                "usage: [MEDUT_PASS=...] %s --server <url> --user <sip:aor> "
                "[--call <uri>|--no-call] [--ptime N] [--preset balanced|poor|lowlat]\n",
                argv[0]);
            return 2;
        }
    }
    if (lab.server.empty() || lab.user.empty()) {
        std::fprintf(stderr, "--server and --user are required (see --help)\n");
        return 2;
    }
    const char* env = std::getenv("MEDUT_PASS");
    lab.pass = env ? env : read_password();

    try {
        lab.start();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "start: %s\n", e.what());
        return 1;
    }
    std::printf("Medut %s — tuning lab. `help` for commands.\n", lab.sdk->version());
    if (autocall) lab.dial(lab.target);

    std::string line;
    std::printf("> ");
    std::fflush(stdout);
    while (std::getline(std::cin, line)) {
        if (!command(lab, line)) break;
        std::printf("> ");
        std::fflush(stdout);
    }
    lab.stop();
    return 0;
}
