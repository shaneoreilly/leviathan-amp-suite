#include "Sessions.h"
#include "Model.h"
#include "SysInfo.h"
#include <regex>

namespace lev {

juce::File Sessions::defaultRoot() { return musicDir().getChildFile("Sessions"); }
juce::File Sessions::root() { return chosenUsable() ? chosen : defaultRoot(); }

int Sessions::countTakes() const {
    int n = 0;
    for (const auto& e : juce::RangedDirectoryIterator(root(), false, "*", juce::File::findDirectories))
        if (e.getFile().getChildFile("session.json").existsAsFile()) ++n;
    return n;
}

/// Every file under `a` is under `b` at the same relative path, with the same size: a copy that can replace it.
static bool sameTree(const juce::File& a, const juce::File& b) {
    for (const auto& e : juce::RangedDirectoryIterator(a, true, "*", juce::File::findFiles))
        if (b.getChildFile(e.getFile().getRelativePathFrom(a)).getSize() != e.getFile().getSize()) return false;
    return true;
}

void Sessions::changeRoot(const juce::File& to, bool moveExisting) {
    if (recording || moving) { message = recording ? "Stop recording before changing the recordings folder." : "Recordings are still being moved."; m.changed(); return; }
    const auto from = root();
    const auto target = to == juce::File() ? defaultRoot() : to;
    if (target == from) return;
    stopPlayback(); stopLiveReamp();
    target.createDirectory();
    auto commit = [this, to] {
        chosen = to == defaultRoot() ? juce::File() : to;
        m.props().setValue("recordingsFolder", chosen.getFullPathName());
        m.props().saveIfNeeded();
        selected = juce::File(); loadedFile = juce::File();
        refresh(); m.changed();
    };
    if (!moveExisting) {
        commit();
        message = "New recordings go to " + target.getFullPathName() + ". Earlier ones stay in " + from.getFullPathName() + ".";
        m.changed();
        return;
    }
    juce::Array<juce::File> takes;
    for (const auto& e : juce::RangedDirectoryIterator(from, false, "*", juce::File::findDirectories)) takes.add(e.getFile());
    moving = true;
    message = juce::String::fromUTF8("Moving recordings\xe2\x80\xa6"); m.changed();
    juce::Thread::launch([this, from, target, takes, commit, flag = alive] {
        int moved = 0; juce::StringArray failed;
        for (int i = 0; i < takes.size(); ++i) {
            const auto d = takes[i];
            juce::MessageManager::callAsync([this, flag, i, n = takes.size()] {
                if (flag->load()) { message = "Moving recordings: " + juce::String(i + 1) + " of " + juce::String(n) + juce::String::fromUTF8("\xe2\x80\xa6"); m.changed(); }
            });
            auto dest = target.getChildFile(d.getFileName());
            if (dest.exists()) dest = target.getNonexistentChildFile(d.getFileName(), {}, true);
            const bool copied = d.copyDirectoryTo(dest) && sameTree(d, dest);
            if (copied && d.deleteRecursively()) ++moved;
            else { if (!copied) dest.deleteRecursively(); failed.add(d.getFileName()); }
        }
        // clean up: the old folder goes once nothing of Leviathan's is left in it (system clutter aside)
        bool removedOld = false;
        if (failed.isEmpty()) {
            for (auto* junk : { ".DS_Store", "desktop.ini", "Thumbs.db" }) from.getChildFile(junk).deleteFile();
            removedOld = from.getNumberOfChildFiles(juce::File::findFilesAndDirectories | juce::File::ignoreHiddenFiles) == 0 && from.deleteRecursively();
        }
        juce::MessageManager::callAsync([this, flag, moved, failed, removedOld, from, target, commit] {
            if (!flag->load()) return;
            moving = false;
            commit();
            message = "Moved " + juce::String(moved) + " recording" + (moved == 1 ? "" : "s") + " to " + target.getFullPathName() + "."
                    + (removedOld ? " The old folder was removed." : "")
                    + (failed.isEmpty() ? juce::String() : " Couldn't move: " + failed.joinIntoString(", ") + " (still in " + from.getFullPathName() + ").");
            m.changed();
        });
    });
}

Sessions::Sessions(Model& model) : m(model) {
    for (auto& t : tmp) t.resize(1 << 18);
    root().createDirectory();
    refresh();
}

Sessions::~Sessions() {
    if (recording) stopRecording();   // quitting mid-take: finish it properly
    alive->store(false);
    m.params.recording.store(false);
    m.params.bkPlaying.store(false);
    m.params.srcPlaying.store(false);
}

const Session* Sessions::current() const {
    for (const auto& s : list) if (s.dir == selected) return &s;
    return nullptr;
}

void Sessions::select(const juce::File& dir) {
    if (dir == selected) return;
    stopPlayback(); stopLiveReamp();
    selection.reset();
    selected = dir;
    loadWaveform();
    m.changed();
}

/// A date and time written into a file name: 20261104_181844, 20261104_18:18:44, 2026-11-04 18.18.44, ... (local time).
juce::Time Sessions::dateInName(const juce::String& s) {
    static const std::regex re(R"((\d{4})[-_.]?(\d{2})[-_.]?(\d{2})[ _T-]+(\d{2})[:.\-/]?(\d{2})(?:[:.\-/]?(\d{2}))?)");
    std::smatch m; const std::string str = s.toStdString();
    if (!std::regex_search(str, m, re)) return {};
    auto g = [&](int i) { return m[(size_t) i].matched ? std::stoi(m[(size_t) i].str()) : 0; };
    const int y = g(1), mo = g(2), d = g(3), h = g(4), mi = g(5), sec = g(6);
    if (y < 1990 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 59) return {};
    return juce::Time(y, mo - 1, d, h, mi, sec);
}

double Sessions::fixWavHeader(const juce::File& f) {
    juce::FileInputStream in(f);
    if (!in.openedOk()) return -1;
    juce::MemoryBlock head; in.readIntoMemoryBlock(head, 65536);
    const auto* b = static_cast<const char*>(head.getData()); const int n = (int) head.getSize();
    auto find = [&](const char* tag) { for (int i = 12; i + 8 <= n; ++i) if (std::memcmp(b + i, tag, 4) == 0) return i; return -1; };
    if (n < 44 || std::memcmp(b, "RIFF", 4) != 0) return -1;
    const int d = find("data"), fm = find("fmt ");
    if (d < 0 || fm < 0 || fm + 24 > n) return -1;
    auto u16 = [&](int o) { uint16_t v; std::memcpy(&v, b + o, 2); return (int) v; };
    auto u32 = [&](int o) { uint32_t v; std::memcpy(&v, b + o, 4); return v; };
    const int ch = u16(fm + 10), bits = u16(fm + 22); const double sr = u32(fm + 12);
    const juce::int64 frame = std::max(ch * bits / 8, 1);
    const juce::int64 actual = (f.getSize() - (d + 8)) / frame * frame;
    if ((juce::int64) u32(d + 4) != actual) {
        juce::FileOutputStream out(f);   // opens for writing at the end; seek back to patch the two sizes
        if (out.openedOk()) {
            const uint32_t riff = (uint32_t) (d + 8 + actual - 8), data = (uint32_t) actual;
            out.setPosition(4); out.write(&riff, 4);
            out.setPosition(d + 4); out.write(&data, 4);
            out.flush();
        }
    }
    return sr > 0 ? (double) (actual / frame) / sr : -1;
}

void Sessions::recover(const juce::File& dir) {
    const auto dry = dir.getChildFile("dry.wav"), wet = dir.getChildFile("wet.wav"), meta = dir.getChildFile("session.json");
    if (!dry.existsAsFile() && !wet.existsAsFile()) return;
    // a take with its session file was finished properly; and never wait here for a cloud download
    if (meta.existsAsFile() || cloudOnly(dry) || cloudOnly(wet)) return;
    const double dd = dry.existsAsFile() ? fixWavHeader(dry) : -1, wd = wet.existsAsFile() ? fixWavHeader(wet) : -1;
    // folder names are "YYYY-MM-DD HH.MM.SS[ name]"
    const auto n = dir.getFileName();
    juce::Time date = dir.getCreationTime();
    if (n.length() >= 19) {
        const auto ymd = juce::StringArray::fromTokens(n.substring(0, 10), "-", ""), hms = juce::StringArray::fromTokens(n.substring(11, 19), ".", "");
        if (ymd.size() == 3 && hms.size() == 3)
            date = juce::Time(ymd[0].getIntValue(), ymd[1].getIntValue() - 1, ymd[2].getIntValue(), hms[0].getIntValue(), hms[1].getIntValue(), hms[2].getIntValue());
    }
    Session s; s.dir = dir; s.date = date; s.duration = std::max(0.0, dd >= 0 ? dd : wd);
    s.name = "Recovered " + date.formatted("%b %d %H:%M");
    auto* o = new juce::DynamicObject();
    const juce::Time utc(date.toMilliseconds() - (juce::int64) date.getUTCOffsetSeconds() * 1000);
    o->setProperty("name", s.name); o->setProperty("date", utc.formatted("%Y-%m-%dT%H:%M:%SZ"));
    o->setProperty("duration", s.duration); o->setProperty("preset", "");
    meta.replaceWithText(juce::JSON::toString(juce::var(o)));
}

static bool newerFirst(const Session& a, const Session& b) { return a.date > b.date; }

bool Sessions::cloudOnly(const juce::File& f) { return sysinfo::isCloudOnly(f.getFullPathName().toStdString()); }

std::optional<Session> Sessions::read(const juce::File& d) {
    const auto v = juce::JSON::parse(d.getChildFile("session.json").loadFileAsString());
    if (!v.isObject()) return {};
    Session s; s.dir = d;
    s.name = v["name"].toString(); s.preset = v["preset"].toString(); s.source = v["source"].toString();
    s.date = juce::Time::fromISO8601(v["date"].toString());
    s.duration = (double) v["duration"];
    if (v["settings"].isObject()) s.settings = Settings::fromJSON(v["settings"]);
    return s;
}

void Sessions::refresh() {
    const auto known = std::move(list);
    list.clear(); waiting.clear();
    std::vector<juce::File> dirs;   // listed first: recover() adds files
    for (const auto& e : juce::RangedDirectoryIterator(root(), false, "*", juce::File::findDirectories)) dirs.push_back(e.getFile());
    for (const auto& d : dirs) {
        // Opening a file that's only in the cloud waits for its download, for ever if the drive is offline, so
        // never do that here: this runs at launch, before the window is up.
        if (cloudOnly(d) || cloudOnly(d.getChildFile("session.json"))) {
            const auto k = std::find_if(known.begin(), known.end(), [&](const Session& s) { return s.dir == d; });
            if (k != known.end()) list.push_back(*k); else waiting.insert(d);
            continue;
        }
        if (!(recording && d == recDir)) recover(d);
        if (auto s = read(d)) list.push_back(std::move(*s));
    }
    std::sort(list.begin(), list.end(), newerFirst);
    if (selected != juce::File() && current() == nullptr) selected = juce::File();
    fetchWaiting();
    m.changed();
}

void Sessions::fetchWaiting() {
    std::vector<juce::File> todo;
    for (const auto& d : waiting) if (fetching.insert(d).second) todo.push_back(d);
    if (todo.empty()) return;
    juce::Thread::launch([this, todo, flag = alive] {
        for (const auto& d : todo) {
            if (!flag->load()) return;
            auto s = read(d);   // waits for the download
            juce::MessageManager::callAsync([this, flag, d, s = std::move(s)] {
                if (!flag->load()) return;
                fetching.erase(d);
                // not waiting any more: the recordings folder changed, or a refresh already listed it.
                // Still nothing: offline, so it stays waiting and the next refresh tries again.
                if (!s || waiting.erase(d) == 0) return;
                list.push_back(*s);
                std::sort(list.begin(), list.end(), newerFirst);
                m.changed();
            });
        }
    });
}

void Sessions::save(const Session& s) {
    auto* o = new juce::DynamicObject();
    o->setProperty("name", s.name);
    // same ISO 8601 form Swift's JSONEncoder writes, so the Mac app reads these sessions too
    const juce::Time utc(s.date.toMilliseconds() - (juce::int64) s.date.getUTCOffsetSeconds() * 1000);
    o->setProperty("date", utc.formatted("%Y-%m-%dT%H:%M:%SZ"));
    o->setProperty("duration", s.duration);
    o->setProperty("preset", s.preset);
    if (s.settings) o->setProperty("settings", s.settings->toVar());
    if (s.source.isNotEmpty()) o->setProperty("source", s.source);
    s.dir.getChildFile("session.json").replaceWithText(juce::JSON::toString(juce::var(o)));
}

std::unique_ptr<juce::AudioFormatWriter> Sessions::openWriter(const juce::File& f, double rate, int channels) {
    f.deleteFile();
    std::unique_ptr<juce::OutputStream> stream = f.createOutputStream();
    if (!stream) return nullptr;
    juce::WavAudioFormat wav;   // 32-bit float, like the Mac app's recordings
    return wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}.withSampleRate(rate).withNumChannels(channels).withBitsPerSample(32)
                                         .withSampleFormat(juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
}

// MARK: - recording

void Sessions::startRecording() {
    if (recording) return;
    if (moving) { message = "Wait for the recordings to finish moving, then record."; m.changed(); return; }
    if (!m.live() || m.engineRate() <= 0) { message = "Turn the amp on to record."; fixIn("amp:on"); m.changed(); return; }
    stopPlayback();
    const double sr = m.engineRate();
    const auto dir = root().getChildFile(juce::Time::getCurrentTime().formatted("%Y-%m-%d %H.%M.%S"));
    dir.createDirectory();
    dryWriter = openWriter(dir.getChildFile("dry.wav"), sr, 1);
    wetWriter = openWriter(dir.getChildFile("wet.wav"), sr, 2);
    if (!dryWriter || !wetWriter) { dryWriter.reset(); wetWriter.reset(); message = "Could not start recording in " + dir.getFullPathName(); fixIn("Library"); m.changed(); return; }
    recDir = dir; recRate = sr; recStart = juce::Time::getCurrentTime(); recSeconds = 0; recFrames = 0;
    liveWave.clear(); liveLo = liveHi = 0; liveN = 0;
    m.params.recDry.reset(); m.params.recL.reset(); m.params.recR.reset();
    m.params.recording.store(true);
    recording = true; message = {};
    m.changed();
}

void Sessions::stopRecording() {
    if (!recording) return;
    m.params.recording.store(false);
    drain();
    const auto frames = (double) recFrames;
    dryWriter.reset(); wetWriter.reset();
    recording = false;
    int n = 0;
    for (const auto& s : list) if (s.name.startsWith("Session ")) n = std::max(n, s.name.fromFirstOccurrenceOf("Session ", false, false).getIntValue());
    Session s; s.dir = recDir; s.name = "Session " + juce::String(n + 1).paddedLeft('0', 2); s.date = recStart;
    s.duration = frames / recRate; s.preset = m.presetName; s.settings = m.s();
    save(s);
    refresh();
    select(s.dir);
}

void Sessions::drain() {
    auto& p = m.params;
    for (;;) {
        const int n = std::min({ p.recDry.available(), p.recL.available(), p.recR.available(), 1 << 18 });
        if (n <= 0) break;
        p.recDry.read(tmp[0].data(), n); p.recL.read(tmp[1].data(), n); p.recR.read(tmp[2].data(), n);
        const float* d[] = { tmp[0].data() }; const float* w[] = { tmp[1].data(), tmp[2].data() };
        if (dryWriter) dryWriter->writeFromFloatArrays(d, 1, n);
        recFrames += n;
        if (wetWriter) wetWriter->writeFromFloatArrays(w, 2, n);
        const int binLen = std::max((int) (recRate / 20), 1);
        for (int i = 0; i < n; ++i) {
            const float x = tmp[1][(size_t) i];
            liveLo = std::min(liveLo, x); liveHi = std::max(liveHi, x);
            if (++liveN >= binLen) { liveWave.push_back(liveLo); liveWave.push_back(liveHi); liveLo = liveHi = 0; liveN = 0; }
        }
    }
}

void Sessions::tick() {
    if (recording) { drain(); recSeconds = (juce::Time::getCurrentTime() - recStart).inSeconds(); }
    auto& p = m.params;
    if (playing) {
        playPos = p.bkPos.load() / playRate;
        if (!p.bkPlaying.load()) { playing = false; playPos = 0; m.changed(); }
    }
    if (p.srcDone.exchange(false)) { liveReamp = false; m.changed(); }
    // audio started only to play a recording back: turn it off again after 2 s with nothing playing
    // (long enough for play()'s 600 ms start-up and for pause / play)
    if (m.playbackOnly && !playing && !liveReamp && !p.bkPlaying.load()) { if (++idleTicks >= 60) { idleTicks = 0; m.stop(); } }
    else idleTicks = 0;
    if (retireCountdown > 0 && --retireCountdown == 0) retired.clear();
}

/// Keep a buffer alive while the audio thread may read it; swapped-out ones are released a second later.
const float* Sessions::hand(std::vector<float> x) {
    live.push_back(std::move(x));
    return live.back().data();
}

// MARK: - playback (through the engine's backing slot, so it plays on your chosen output)

void Sessions::play(double from, double to) {
    auto* s = current();
    if (!s) return;
    if (!m.running || m.engineRate() <= 0) {
        // audio is off: start it, then play from the same point once the engine is up
        if (!m.running) { m.start(false); juce::Timer::callAfterDelay(600, [this, from, to] { if (m.running) play(from, to); }); }
        return;
    }
    stopLiveReamp();
    const double sr = m.engineRate();
    const auto file = playDry && s->dry().existsAsFile() ? s->dry() : s->wet();   // dry is mono: both sides
    if (loadedFile != file || loadedRate != sr) {
        auto a = loadAudio(file, sr);
        if (a.channels.empty()) { message = "Could not read the recording."; m.changed(); return; }
        loadedCh = std::move(a.channels); loadedFile = file; loadedRate = sr;
    }
    WavData w; w.channels = loadedCh; w.rate = sr;
    auto& p = m.params;
    p.bkPlaying.store(false);
    for (auto& b : live) retired.push_back(std::move(b));
    live.clear(); retireCountdown = 30;
    const int full = (int) w.channels[0].size();
    const int len = to >= 0 ? juce::jlimit(1, full, (int) (to * sr)) : full;   // the engine stops at bkLen
    const float* l = hand(w.channels[0]);
    const float* r = w.channels.size() > 1 ? hand(w.channels[1]) : l;
    p.bkL.store(l); p.bkR.store(r); p.bkLen.store(len); p.bkLoop.store(false); p.bkVol = 0;
    p.bkPos.store(std::min((int) (from * sr), std::max(len - 1, 0)));
    p.bkPlaying.store(true, std::memory_order_release);
    playLen = len; fullLen = full; playRate = sr; playing = true;
    m.changed();
}

void Sessions::setPlayDry(bool dry) {
    if (dry == playDry) return;
    playDry = dry;
    if (playing) play(playPos, playLen < fullLen ? (double) playLen / playRate : -1.0);
    m.changed();
}

void Sessions::seek(double t) {
    // still playing the right range in the engine: just move the playhead; otherwise (stopped, ran off the end, or the
    // selection changed under it) start again from t, up to the end of the selection if there is one
    const int want = selection ? juce::jlimit(1, std::max(fullLen, 1), (int) (selection->second * playRate)) : fullLen;
    if (playing && m.params.bkPlaying.load() && want == playLen) { m.params.bkSeek.store(juce::jlimit(0, std::max(playLen - 1, 0), (int) (t * playRate))); playPos = t; }
    else play(t, selection ? selection->second : -1.0);
}

void Sessions::stopPlayback() {
    m.params.bkPlaying.store(false);
    if (playing) { playing = false; m.changed(); }
}

// MARK: - live re-amp

void Sessions::startLiveReamp() {
    auto* s = current();
    if (!s) return;
    if (!m.running || m.engineRate() <= 0) { message = "Turn the amp on to re-amp."; fixIn("amp:on"); m.changed(); return; }
    stopPlayback();
    auto w = loadAudio(s->dry(), m.engineRate());
    if (w.channels.empty()) { message = "This session has no dry take."; m.changed(); return; }
    auto& p = m.params;
    p.srcPlaying.store(false);
    for (auto& b : live) retired.push_back(std::move(b));
    live.clear(); retireCountdown = 30;
    const int len = (int) w.channels[0].size();
    p.srcPtr.store(hand(w.channels[0])); p.srcLen.store(len); p.srcPos.store(0); p.srcLoop.store(true); p.srcDone.store(false);
    p.srcPlaying.store(true, std::memory_order_release);
    liveReamp = true;
    m.changed();
}

void Sessions::stopLiveReamp() {
    m.params.srcPlaying.store(false);
    if (liveReamp) { liveReamp = false; m.changed(); }
}

// MARK: - offline re-amp

void Sessions::reamp() {
    auto* s = current();
    if (!s || rendering) return;
    const double sr = m.engineRate() > 0 ? m.engineRate() : 48000;
    auto w = loadAudio(s->dry(), sr);
    if (w.channels.empty()) { message = "This session has no dry take."; m.changed(); return; }
    stopPlayback(); stopLiveReamp();
    std::shared_ptr<OfflineRig> rig = m.offlineRig(sr);
    const Settings settings = m.s(); const juce::String preset = m.presetName;
    const juce::File wet = s->wet(), backup = s->dir.getChildFile("wet-original.wav"), dir = s->dir;
    rendering = 0; m.changed();
    auto x = std::make_shared<std::vector<float>>(std::move(w.channels[0]));
    auto aliveFlag = alive;
    juce::Thread::launch([this, aliveFlag, rig, x, sr, wet, backup, dir, settings, preset] {
        const int tail = (int) (sr * 2), total = (int) x->size() + tail, block = 512;   // let delay/reverb ring out
        x->resize((size_t) total, 0.0f);
        std::vector<float> l((size_t) total), r((size_t) total);
        for (int i = 0; i < total; i += block) {
            const int n = std::min(block, total - i);
            rig->dsp->process(x->data() + i, l.data() + i, r.data() + i, n);
            if ((i / block) % 400 == 0) {
                const double prog = (double) i / total;
                juce::MessageManager::callAsync([this, aliveFlag, prog] { if (aliveFlag->load()) { rendering = prog; m.changed(); } });
            }
        }
        bool ok = true;
        if (!backup.existsAsFile() && wet.existsAsFile()) ok = wet.moveFileTo(backup);
        if (ok) ok = writeWav(wet, { l.data(), r.data() }, total, sr);
        juce::MessageManager::callAsync([this, aliveFlag, ok, dir, settings, preset] {
            if (!aliveFlag->load()) return;
            rendering.reset();
            if (!ok) { message = "Re-amp failed: couldn't write the new take."; m.changed(); return; }
            for (auto& s2 : list) if (s2.dir == dir) { s2.preset = preset; s2.settings = settings; save(s2); }
            refresh(); loadWaveform();
            message = "Re-amped with \"" + preset + "\". The original wet take is kept as wet-original.wav.";
            m.changed();
        });
    });
}

// MARK: - manage

void Sessions::loadPreset() {
    auto* s = current();
    if (!s || !s->settings) return;
    m.presetName = s->preset;
    m.setSettings(*s->settings);
}

// MARK: - trim

std::optional<double> Sessions::trimFiles(const juce::File& dir, double start, double end, bool keep) {
    const auto backup = dir.getChildFile("untrimmed");
    juce::Array<juce::File> files;
    for (auto* n : { "dry.wav", "wet.wav", "wet-original.wav" }) if (dir.getChildFile(n).existsAsFile()) files.add(dir.getChildFile(n));
    if (!backup.isDirectory()) {
        if (!backup.createDirectory()) return std::nullopt;
        for (auto& f : files) if (!f.copyFileTo(backup.getChildFile(f.getFileName()))) return std::nullopt;
    }
    std::optional<double> length;
    for (auto& f : files) {
        auto w = loadAudio(f, 0, 24 * 3600);
        if (w.rate <= 0 || w.channels.empty()) return std::nullopt;
        const int total = (int) w.channels[0].size();
        const int a = juce::jlimit(0, total, (int) (start * w.rate)), b = juce::jlimit(a, total, (int) (end * w.rate));
        if (b <= a) continue;
        std::vector<std::vector<float>> cutOut;   // keep == false: before a, then after b, crossfaded over xf frames
        std::vector<const float*> ch;
        int frames = b - a;
        if (keep) {
            for (auto& c : w.channels) ch.push_back(c.data() + a);
        } else {
            const int xf = std::min({ (int) (0.005 * w.rate), a, total - b });
            frames = a + (total - b) - xf;
            if (frames <= 0) continue;
            for (auto& c : w.channels) {
                std::vector<float> o((size_t) frames);
                std::copy(c.begin(), c.begin() + (a - xf), o.begin());
                for (int i = 0; i < xf; ++i) {
                    const float t = (float) (i + 1) / (float) (xf + 1);
                    o[(size_t) (a - xf + i)] = c[(size_t) (a - xf + i)] * (1 - t) + c[(size_t) (b + i)] * t;
                }
                std::copy(c.begin() + (b + xf), c.end(), o.begin() + a);
                cutOut.push_back(std::move(o));
            }
            for (auto& c : cutOut) ch.push_back(c.data());
        }
        const auto tmp = dir.getChildFile(".trim-" + f.getFileName());
        if (!writeWav(tmp, ch, frames, w.rate) || !tmp.moveFileTo(f)) return std::nullopt;
        if (f.getFileName() == "wet.wav" || !length) length = (double) frames / w.rate;
    }
    return length;
}

void Sessions::trimTake(double start, double end, bool keep) {
    auto* s = current();
    if (!s || end - start < 0.05) return;
    stopPlayback(); stopLiveReamp();
    const auto len = trimFiles(s->dir, start, end, keep);
    if (!len) { message = "Couldn't trim this recording."; m.changed(); return; }
    Session copy = *s; copy.duration = *len; save(copy);
    loadedFile = juce::File();
    refresh(); loadWaveform(); m.changed();
}

bool Sessions::canRestoreUntrimmed() const {
    auto* s = current();
    return s && s->dir.getChildFile("untrimmed").isDirectory();
}

void Sessions::restoreUntrimmed() {
    auto* s = current();
    if (!s) return;
    stopPlayback(); stopLiveReamp();
    const auto backup = s->dir.getChildFile("untrimmed");
    for (const auto& e : juce::RangedDirectoryIterator(backup, false, "*.wav", juce::File::findFiles))
        e.getFile().moveFileTo(s->dir.getChildFile(e.getFile().getFileName()));
    backup.deleteRecursively();
    Session copy = *s;
    const auto main = s->wet().existsAsFile() ? s->wet() : s->dry();
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    if (std::unique_ptr<juce::AudioFormatReader> rd(fm.createReaderFor(main)); rd && rd->sampleRate > 0) copy.duration = (double) rd->lengthInSamples / rd->sampleRate;
    save(copy);
    loadedFile = juce::File();
    refresh(); loadWaveform(); m.changed();
}

void Sessions::rename(const juce::String& name) {
    if (name.trim().isEmpty()) return;
    for (auto& s : list) if (s.dir == selected) { s.name = name.trim(); save(s); }
    refresh();
}

/// To the Recycle Bin on desktop. Android has none (JUCE's moveToTrash does nothing there), so the take is deleted,
/// after asking, since that can't be undone.
static void trashTake(const juce::File& dir, std::function<void()> after) {
#if JUCE_ANDROID
    auto opts = juce::MessageBoxOptions().withIconType(juce::MessageBoxIconType::WarningIcon)
        .withTitle("Delete this recording?")
        .withMessage("It will be deleted from this phone. This can't be undone.")
        .withButton("Delete", 1).withButton("Cancel", 0);
    juce::AlertWindow::showAsync(opts, [dir, after](int r) { if (r == 1 && dir.deleteRecursively()) after(); });
#else
    dir.moveToTrash();
    after();
#endif
}

void Sessions::remove() {
    auto* s = current();
    if (!s) return;
    stopPlayback(); stopLiveReamp();
    const auto dir = s->dir;
    trashTake(dir, [this, dir, flag = alive] {
        if (!flag->load()) return;
        if (selected == dir) selected = juce::File();
        refresh(); m.changed();
    });
}

void Sessions::remove(const juce::File& dir) {
    if (dir == selected) { remove(); return; }
    trashTake(dir, [this, flag = alive] { if (flag->load()) { refresh(); m.changed(); } });
}

void Sessions::share(ShareKind kind) {
    auto* s = current();
    if (!s || !canShare) return;
    const bool amped = kind != ShareKind::rawWav, m4a = kind == ShareKind::ampedForMessages;
    const auto src = amped ? s->wet() : s->dry();
    if (!src.existsAsFile()) { message = amped ? "This take has no amped (wet) file." : "This take has no raw (dry) file."; m.changed(); return; }
    // Shared under the take's name, not dry.wav / wet.wav. WAV as 16-bit (takes are 32-bit float, which many players
    // can't play); for messages as AAC (.m4a), since chat apps like WhatsApp play no WAV at all.
    const auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("Share");
    const auto out = dir.getChildFile(juce::File::createLegalFileName(s->name.isNotEmpty() ? s->name : juce::String("Leviathan take"))
                                      + (amped ? " (amped)" : " (raw)") + (m4a ? ".m4a" : ".wav"));
    message = juce::String::fromUTF8("Preparing the file to share\xe2\x80\xa6"); m.changed();
    juce::Thread::launch([this, src, dir, out, m4a, flag = alive] {
        dir.deleteRecursively(); dir.createDirectory();
        auto w = loadAudio(src, 0, 24 * 3600);
        std::vector<const float*> ch;
        for (auto& c : w.channels) ch.push_back(c.data());
        const int frames = ch.empty() ? 0 : (int) w.channels[0].size();
        const bool ok = w.rate > 0 && frames > 0 && (m4a ? writeM4A(out, ch, frames, w.rate) : writeWav(out, ch, frames, w.rate, true));
        juce::MessageManager::callAsync([this, out, ok, flag] {
            if (!flag->load()) return;
            message = ok ? juce::String() : juce::String("Couldn't prepare the file to share.");
            m.changed();
            if (ok) shareBox = juce::ContentSharer::shareFilesScoped({ juce::URL(out) }, [](bool, const juce::String&) {});
        });
    });
}

void Sessions::reveal() { if (auto* s = current(); s && canRevealFiles) s->wet().revealToUser(); }

void Sessions::importRecordings() {
    // Windows' native dialog picks files or a folder, not both at once: ask which
    juce::PopupMenu menu;
    menu.addItem(juce::String::fromUTF8("Choose recordings (WAV)\xe2\x80\xa6"), [this] {
        auto chooser = std::make_shared<juce::FileChooser>("Choose WAV recordings", juce::File(), "*.wav;*.wave;*.aif;*.aiff;*.flac");
        chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::canSelectMultipleItems,
                             [this, chooser](const juce::FileChooser& fc) { importFiles(pickedFiles(fc)); });
    });
    menu.addItem(juce::String::fromUTF8("Choose a folder of recordings\xe2\x80\xa6"), [this] {
        auto chooser = std::make_shared<juce::FileChooser>("Choose a folder of WAV recordings", juce::File());
        chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                             [this, chooser](const juce::FileChooser& fc) { importFiles(pickedFiles(fc)); });
    });
    menu.showMenuAsync({});
}

/// Files named as a pair (`Dry_<name>` + `Wet_<name>`, or `<name> dry` + `<name> wet`) become one take; any other
/// file becomes a take of its own, treated as a dry DI recording so it can be re-amped through the rig.
void Sessions::importFiles(const juce::Array<juce::File>& picked) {
    if (picked.isEmpty()) return;
    const juce::StringArray exts { "wav", "wave", "aif", "aiff", "flac" };
    juce::Array<juce::File> files;
    for (const auto& f : picked) {
        if (f.isDirectory()) { for (const auto& e : juce::RangedDirectoryIterator(f, false, "*", juce::File::findFiles)) files.add(e.getFile()); }
        else files.add(f);
    }
    auto split = [](const juce::File& f, juce::String& name, juce::String& tag) {
        const auto n = f.getFileNameWithoutExtension(), low = n.toLowerCase();
        for (const char* t : { "dry", "wet" }) {
            for (const auto& pre : { juce::String(t) + "_", juce::String(t) + " ", juce::String(t) + "-" })
                if (low.startsWith(pre)) { name = n.substring(pre.length()); tag = t; return true; }
            for (const auto& suf : { " " + juce::String(t), "_" + juce::String(t), "-" + juce::String(t) })
                if (low.endsWith(suf)) { name = n.dropLastCharacters(suf.length()); tag = t; return true; }
        }
        return false;
    };
    std::map<juce::String, juce::File> dries, wets; std::vector<std::pair<juce::String, juce::File>> singles;
    for (const auto& f : files) {
        if (!exts.contains(f.getFileExtension().trimCharactersAtStart(".").toLowerCase())) continue;
        juce::String n, t;
        if (split(f, n, t)) (t == "dry" ? dries : wets)[n] = f; else singles.emplace_back(f.getFileNameWithoutExtension(), f);
    }
    for (auto it = dries.begin(); it != dries.end();) { if (!wets.count(it->first)) { singles.emplace_back(it->first, it->second); it = dries.erase(it); } else ++it; }
    for (auto it = wets.begin(); it != wets.end();) { if (!dries.count(it->first)) { singles.emplace_back(it->first, it->second); it = wets.erase(it); } else ++it; }

    juce::StringArray have; for (const auto& s : list) have.add(s.name);
    int added = 0;
    juce::Array<juce::File> importedFrom;
    auto add = [&](const juce::String& name, const juce::File& dry, const juce::File& wet) {
        if (have.contains(name)) return;
        // the date in the file name (e.g. Dry_20261104_18:18:44), else when the file was last changed
        auto date = dateInName(name);
        if (date == juce::Time()) date = dateInName(wet.getFileNameWithoutExtension());
        if (date == juce::Time()) date = wet.getLastModificationTime();
        const auto dir = root().getChildFile(date.formatted("%Y-%m-%d %H.%M.%S") + " " + juce::File::createLegalFileName(name));
        if (!dir.createDirectory()) return;
        // stored as WAV whatever came in, so every take in the library is the same format
        auto copy = [](const juce::File& src, const juce::File& dst) {
            if (src.hasFileExtension("wav;wave")) return src.copyFileTo(dst);
            auto w = readAudio(src, (int64_t) 48000 * 60 * 60);
            if (w.channels.empty()) return false;
            std::vector<const float*> ch; for (auto& c : w.channels) ch.push_back(c.data());
            return writeWav(dst, ch, (int) w.channels[0].size(), w.rate);
        };
        if (!copy(dry, dir.getChildFile("dry.wav")) || !copy(wet, dir.getChildFile("wet.wav"))) { dir.deleteRecursively(); return; }
        Session s; s.dir = dir; s.name = name; s.date = date; s.source = "import";
        if (std::unique_ptr<juce::AudioFormatReader> r(juce::WavAudioFormat().createReaderFor(dir.getChildFile("wet.wav").createInputStream().release(), true)); r)
            s.duration = r->lengthInSamples / r->sampleRate;
        save(s);
        added++;
        importedFrom.addIfNotAlreadyThere(dry); importedFrom.addIfNotAlreadyThere(wet);
    };
    for (const auto& [n, d] : dries) add(n, d, wets[n]);
    std::sort(singles.begin(), singles.end(), [](auto& a, auto& b) { return a.first < b.first; });
    for (const auto& [n, f] : singles) add(n, f, f);
    refresh();
    message = added == 0 ? juce::String("Nothing new to import.") : "Imported " + juce::String(added) + " recording" + (added == 1 ? "" : "s") + ".";
    m.setScreen(Screen::recordings);
    // Android: the picker gave copies of the originals (content links), which Leviathan can't move or delete
    if (importedFrom.isEmpty() || onAndroid) return;
    // offer to move the originals to the Recycle Bin so the takes live only in Leviathan (recoverable from there)
    const int n = importedFrom.size();
    auto opts = juce::MessageBoxOptions().withIconType(juce::MessageBoxIconType::QuestionIcon)
        .withTitle("Move the " + juce::String(n) + " original file" + (n == 1 ? "" : "s") + " to the Recycle Bin?")
        .withMessage("Copies are now in Leviathan's recordings. Moving the originals to the Recycle Bin leaves them only in Leviathan; "
                     "you can restore them from there. If another app keeps its recordings in that folder, it may no longer find them.")
        .withButton("Keep Originals", 0).withButton("Move to Recycle Bin", 1);
    auto aliveFlag = alive;
    juce::AlertWindow::showAsync(opts, [this, aliveFlag, importedFrom](int result) {
        if (!aliveFlag->load() || result != 1) return;
        int moved = 0; for (const auto& f : importedFrom) if (f.moveToTrash()) moved++;
        message = "Imported, and moved " + juce::String(moved) + " original file" + (moved == 1 ? "" : "s") + " to the Recycle Bin.";
        m.changed();
    });
}

// MARK: - waveform

void Sessions::loadWaveform() {
    waveform.clear();
    auto* s = current();
    if (!s) return;
    const auto file = s->wet().existsAsFile() ? s->wet() : s->dry();
    const int gen = ++waveGen;
    auto aliveFlag = alive;
    juce::Thread::launch([this, aliveFlag, file, gen] {
        auto w = loadAudio(file, 0);
        if (w.channels.empty()) return;
        const auto& x = w.channels[0];
        const size_t buckets = 1500, per = std::max<size_t>(x.size() / buckets, 1);
        std::vector<float> out; out.reserve(buckets * 2);
        for (size_t i = 0; i < x.size(); i += per) {
            float lo = 0, hi = 0;
            for (size_t k = i; k < std::min(i + per, x.size()); ++k) { lo = std::min(lo, x[k]); hi = std::max(hi, x[k]); }
            out.push_back(lo); out.push_back(hi);
        }
        juce::MessageManager::callAsync([this, aliveFlag, gen, out = std::move(out)]() mutable {
            if (aliveFlag->load() && gen == waveGen.load()) { waveform = std::move(out); m.changed(); }
        });
    });
}

} // namespace lev
