#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include "BinaryData.h"
using namespace juce;
using APVTS = AudioProcessorValueTreeState;
using Arr = dsp::IIR::ArrayCoefficients<float>;

static String id(const char* s, int i) { return s + String(i); }
static const Colour cols[5] { Colour(0xff00b7ff), Colour(0xff25e85a), Colour(0xffffa000), Colour(0xffff22c8), Colour(0xff9b4dff) };

static std::array<float,6> design(int type, double sr, float f, float q, float db)
{
    f = jmin(f, (float) sr * 0.45f);
    const float g = Decibels::decibelsToGain(db);
    if (type == 0) return Arr::makeLowShelf(sr, f, q, g);
    if (type == 2) return Arr::makeNotch(sr, f, q);
    if (type == 3) return Arr::makeHighShelf(sr, f, q, g);
    return Arr::makePeakFilter(sr, f, q, g);
}

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto num = [&](String pid, String name, float lo, float hi, float def, float mid = 0) {
        NormalisableRange<float> r(lo, hi, 0.01f);
        if (mid > 0) r.setSkewForCentre(mid);
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{pid, 1}, name, r, def));
    };
    auto sw = [&](String pid, String name, bool def) { l.add(std::make_unique<AudioParameterBool>(ParameterID{pid, 1}, name, def)); };
    const float f[] {80, 200, 1000, 5000, 12000}, g[] {3, 2.5f, -3, 4, 3}, q[] {0.7f, 1, 2, 1.2f, 0.7f};
    const int t[] {0, 1, 1, 1, 3};
    for (int i = 0; i < 5; ++i) {
        const String b = "Banda " + String(i + 1) + " ";
        sw(id("on", i), b + "On", true);
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{id("type", i), 1}, b + "Tipo", StringArray{"Low Shelf","Peak","Notch","High Shelf"}, t[i]));
        num(id("freq", i), b + "Freq", 20, 20000, f[i], 1000);
        num(id("gain", i), b + "Gain", -18, 18, g[i]);
        num(id("q", i), b + "Q", 0.1f, 10, q[i], 1);
    }
    sw("deess", "De-Esser", false); num("dsThr", "De-Ess Umbral", -60, 0, -28);
    sw("comp", "Compressor", false); num("cThr", "Comp Umbral", -60, 0, -18); num("cRat", "Comp Ratio", 1, 20, 3);
    sw("gate", "Gate", false); num("gThr", "Gate Umbral", -80, 0, -50);
    sw("lim", "Limiter", true); num("width", "Stereo Width", 0, 2, 1);
    sw("mono", "Mono", false); num("out", "Salida dB", -24, 24, 0);
    return l;
}

struct Proc : AudioProcessor
{
    APVTS state { *this, nullptr, "BVEQ", layout() };
    dsp::IIR::Filter<float> eq[2][5];
    dsp::LinkwitzRileyFilter<float> split;
    dsp::Compressor<float> comp;
    dsp::NoiseGate<float> gate;
    float dsEnv = 0, limGain = 1;
    double sr = 44100;
    std::atomic<float> inPeak {0}, outPeak {0};
    std::array<std::atomic<float>, 2048> scope {};
    std::atomic<int> pos {0};

    Proc() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo(), true)
                                             .withOutput("Out", AudioChannelSet::stereo(), true)) {}
    float v(const String& p) const { return state.getRawParameterValue(p)->load(); }

    void updateEq() {
        for (int i = 0; i < 5; ++i) {
            auto c = design((int) v(id("type", i)), sr, v(id("freq", i)), v(id("q", i)), v(id("gain", i)));
            for (auto& ch : eq) *ch[i].coefficients = c;
        }
    }
    void prepareToPlay(double rate, int block) override {
        sr = rate;
        dsp::ProcessSpec spec { rate, (uint32) block, 2 };
        updateEq();
        for (auto& ch : eq) for (auto& f : ch) f.reset();
        split.prepare(spec); split.setCutoffFrequency(6000);
        comp.prepare(spec); gate.prepare(spec);
        gate.setRatio(4); gate.setAttack(2); gate.setRelease(120);
        comp.setAttack(8); comp.setRelease(100);
        dsEnv = 0; limGain = 1;
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& b) const override {
        auto o = b.getMainOutputChannelSet();
        return o == b.getMainInputChannelSet() && (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo());
    }
    void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override {
        ScopedNoDenormals nd;
        const int n = buf.getNumSamples(), nc = jmin(2, buf.getNumChannels());
        inPeak = buf.getMagnitude(0, n);
        updateEq();
        gate.setThreshold(v("gThr")); comp.setThreshold(v("cThr")); comp.setRatio(v("cRat"));
        const bool useGate = v("gate") > .5f, useDs = v("deess") > .5f, useComp = v("comp") > .5f,
                   useLim = v("lim") > .5f, mono = v("mono") > .5f;
        bool on[5]; for (int i = 0; i < 5; ++i) on[i] = v(id("on", i)) > .5f;
        const float dsThr = Decibels::decibelsToGain(v("dsThr")), out = Decibels::decibelsToGain(v("out")), width = v("width");
        const float att = (float) std::exp(-1.0 / (0.001 * sr)), rel = (float) std::exp(-1.0 / (0.08 * sr));
        const float ceiling = Decibels::decibelsToGain(-0.3f);
        for (int s = 0; s < n; ++s) {
            float x[2] {0, 0}, lo[2] {0, 0}, hi[2] {0, 0}, side = 0;
            for (int c = 0; c < nc; ++c) {
                x[c] = buf.getSample(c, s);
                if (useGate) x[c] = gate.processSample(c, x[c]);
                for (int i = 0; i < 5; ++i) { const float y = eq[c][i].processSample(x[c]); if (on[i]) x[c] = y; }
                split.processSample(c, x[c], lo[c], hi[c]);
                side = jmax(side, std::abs(hi[c]));
            }
            dsEnv = side + (side > dsEnv ? att : rel) * (dsEnv - side);
            const float dsGain = dsEnv > dsThr ? std::pow(dsThr / dsEnv, 0.75f) : 1.0f;
            for (int c = 0; c < nc; ++c) {
                if (useDs) x[c] = lo[c] + hi[c] * dsGain;
                if (useComp) x[c] = comp.processSample(c, x[c]);
            }
            if (nc == 2) {
                const float m = 0.5f * (x[0] + x[1]), sd = mono ? 0.0f : 0.5f * (x[0] - x[1]) * width;
                x[0] = m + sd; x[1] = m - sd;
            }
            x[0] *= out; x[1] *= out;
            if (useLim) {
                const float pk = jmax(std::abs(x[0]), std::abs(x[1]));
                const float target = pk > ceiling ? ceiling / pk : 1.0f;
                limGain = target < limGain ? target : target + rel * (limGain - target);
                x[0] *= limGain; x[1] *= limGain;
            }
            for (int c = 0; c < nc; ++c) buf.setSample(c, s, x[c]);
            const int p = pos.load(); scope[(size_t) p] = x[0]; pos = (p + 1) % 2048;
        }
        outPeak = buf.getMagnitude(0, n);
    }
    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Bachata Vocal EQ Pro"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    void getStateInformation(MemoryBlock& d) override { if (auto x = state.copyState().createXml()) copyXmlToBinary(*x, d); }
    void setStateInformation(const void* d, int size) override {
        if (auto x = getXmlFromBinary(d, size)) if (x->hasTagName("BVEQ")) state.replaceState(ValueTree::fromXml(*x));
    }
};

struct Preset { const char* name; float g[5], f2, f4, cThr, ratio, dsThr, width; };
static const Preset presets[] {
    {"Voz Bachata Profesional", {3,2.5f,-3,4,3}, 200,5000,-18,3,-28,1},
    {"Voz masculina grave", {-3,-2,-1.5f,3,2}, 250,3500,-18,3,-28,1},
    {"Voz masculina aguda", {-2,1.5f,-2,2,2}, 220,4500,-18,3,-30,1},
    {"Voz femenina", {-6,-1,-1.5f,2.5f,2.5f}, 300,5500,-18,2.5f,-30,1},
    {"Voces secundarias", {-6,-2,-2,1.5f,1.5f}, 300,4000,-22,4,-30,1.2f},
    {"Coros", {-8,-3,-1,1,3}, 350,4000,-22,4,-30,1.5f},
    {"Dobles vocales", {-8,-3,-2,1,1}, 300,3500,-24,5,-32,1.4f},
    {"Bachata romantica", {0,1.5f,-2,2,2}, 200,4000,-18,2.5f,-30,1},
    {"Bachata moderna", {-2,0,-3,4,4}, 250,5000,-20,4,-30,1.1f},
    {"Regueton", {-3,-1,-3,4,3.5f}, 300,4500,-22,5,-30,1},
    {"Merengue", {-4,-1,-2,4.5f,2}, 300,3500,-20,4,-28,1},
    {"Brillante y natural", {-2,-1,-1,2,3}, 300,6000,-16,2,-28,1}
};

struct Graph : Component
{
    Proc& p; int drag = -1;
    dsp::FFT fft {11};
    dsp::WindowingFunction<float> win {2048, dsp::WindowingFunction<float>::hann};
    Graph(Proc& pr) : p(pr) {}
    float fx(float f) const { return getWidth() * std::log(f / 20) / std::log(1000.0f); }
    float xf(float x) const { return 20 * std::pow(1000.0f, x / getWidth()); }
    float gy(float db) const { return getHeight() * (0.5f - db / 36); }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff070a18));
        g.setFont(FontOptions(12.0f));
        for (float f : {50.f,100.f,200.f,500.f,1000.f,2000.f,5000.f,10000.f}) {
            g.setColour(Colour(0xff222a4a)); g.drawVerticalLine((int) fx(f), 0, (float) getHeight());
            g.setColour(Colours::grey); g.drawText(String((int) f), (int) fx(f) + 3, getHeight() - 16, 50, 14, Justification::left);
        }
        for (int d = -12; d <= 12; d += 6) {
            g.setColour(Colour(0xff222a4a)); g.drawHorizontalLine((int) gy((float) d), 0, (float) getWidth());
            g.setColour(Colours::grey); g.drawText(String(d) + " dB", 3, (int) gy((float) d) - 14, 50, 14, Justification::left);
        }
        std::array<float, 4096> data {};
        const int start = p.pos.load();
        for (int i = 0; i < 2048; ++i) data[(size_t) i] = p.scope[(size_t) ((start + i) % 2048)].load();
        win.multiplyWithWindowingTable(data.data(), 2048);
        fft.performFrequencyOnlyForwardTransform(data.data());
        for (int x = 0; x < getWidth(); x += 7) {
            const int bin = jlimit(1, 1023, (int) (xf((float) x) * 2048 / p.sr));
            const float db = Decibels::gainToDecibels(data[(size_t) bin] / 512, -80.0f);
            const float h = jmax(0.0f, (db + 80) / 80) * getHeight() * 0.6f;
            g.setColour(Colour(0xff3457ff).withAlpha(0.45f)); g.fillRect((float) x, getHeight() - h, 5.0f, h);
        }
        dsp::IIR::Coefficients<float> c[5];
        for (int i = 0; i < 5; ++i) c[i] = design((int) p.v(id("type", i)), p.sr, p.v(id("freq", i)), p.v(id("q", i)), p.v(id("gain", i)));
        Path path;
        for (int x = 0; x <= getWidth(); x += 2) {
            double m = 1;
            for (int i = 0; i < 5; ++i) if (p.v(id("on", i)) > .5f) m *= c[i].getMagnitudeForFrequency(jmin((double) xf((float) x), p.sr * .49), p.sr);
            const float y = gy(Decibels::gainToDecibels((float) m, -40.0f));
            if (x == 0) path.startNewSubPath(0, y); else path.lineTo((float) x, y);
        }
        g.setGradientFill(ColourGradient(cols[0], 0, 0, cols[3], (float) getWidth(), 0, false));
        g.strokePath(path, PathStrokeType(3));
        for (int i = 0; i < 5; ++i) {
            Rectangle<float> r(24, 24); r.setCentre(fx(p.v(id("freq", i))), gy(p.v(id("gain", i))));
            g.setColour(cols[i]); g.fillEllipse(r);
            g.setColour(Colours::white); g.drawText(String(i + 1), r, Justification::centred);
        }
    }
    void set(const String& pid, float val) { auto* a = p.state.getParameter(pid); a->setValueNotifyingHost(a->convertTo0to1(val)); }
    void gesture(bool begin) {
        for (auto* s : {"freq", "gain"}) { auto* a = p.state.getParameter(id(s, drag)); if (begin) a->beginChangeGesture(); else a->endChangeGesture(); }
    }
    void mouseDown(const MouseEvent& e) override {
        for (int i = 0; i < 5; ++i)
            if (e.position.getDistanceFrom({fx(p.v(id("freq", i))), gy(p.v(id("gain", i)))}) < 16) { drag = i; gesture(true); break; }
    }
    void mouseDrag(const MouseEvent& e) override {
        if (drag < 0) return;
        set(id("freq", drag), jlimit(20.0f, 20000.0f, xf(e.position.x)));
        set(id("gain", drag), jlimit(-18.0f, 18.0f, (0.5f - e.position.y / getHeight()) * 36));
    }
    void mouseUp(const MouseEvent&) override { if (drag >= 0) gesture(false); drag = -1; }
};

struct Splash : Component
{
    Image img = ImageCache::getFromMemory(BinaryData::splash_png, BinaryData::splash_pngSize);
    void paint(Graphics& g) override { g.fillAll(Colours::black); g.drawImageWithin(img, 0, 0, getWidth(), getHeight(), RectanglePlacement::centred); }
    void mouseDown(const MouseEvent&) override { setVisible(false); }
};

struct Content : Component, Timer
{
    Proc& p; Graph graph; Splash splash;
    OwnedArray<Slider> knobs; OwnedArray<ToggleButton> toggles; OwnedArray<ComboBox> types;
    OwnedArray<Label> labels;
    OwnedArray<APVTS::SliderAttachment> sa; OwnedArray<APVTS::ButtonAttachment> ba; OwnedArray<APVTS::ComboBoxAttachment> ca;
    ComboBox presetBox; TextButton save {"Guardar"}, load {"Cargar"};
    std::unique_ptr<FileChooser> chooser;
    float in = 0, out = 0;

    void knob(const String& pid, const String& text, Rectangle<int> r, Colour c) {
        auto* s = knobs.add(new Slider(Slider::RotaryHorizontalVerticalDrag, Slider::TextBoxBelow));
        s->setColour(Slider::rotarySliderFillColourId, c);
        addAndMakeVisible(s); s->setBounds(r.withTrimmedTop(14));
        sa.add(new APVTS::SliderAttachment(p.state, pid, *s));
        auto* l = labels.add(new Label({}, text));
        l->setJustificationType(Justification::centred); addAndMakeVisible(l); l->setBounds(r.withHeight(16));
    }
    void toggle(const String& pid, const String& text, Rectangle<int> r) {
        auto* b = toggles.add(new ToggleButton(text));
        addAndMakeVisible(b); b->setBounds(r);
        ba.add(new APVTS::ButtonAttachment(p.state, pid, *b));
    }
    Content(Proc& pr) : p(pr), graph(pr) {
        setSize(1100, 700);
        addAndMakeVisible(graph); graph.setBounds(16, 80, 1020, 280);
        for (int i = 0; i < 5; ++i) {
            const int x = 16 + i * 218;
            toggle(id("on", i), "Banda " + String(i + 1), {x + 8, 372, 190, 24});
            auto* t = types.add(new ComboBox());
            t->addItemList({"Low Shelf","Peak","Notch","High Shelf"}, 1);
            addAndMakeVisible(t); t->setBounds(x + 8, 400, 190, 26);
            ca.add(new APVTS::ComboBoxAttachment(p.state, id("type", i), *t));
            knob(id("gain", i), "Gain dB", {x + 50, 432, 110, 100}, cols[i]);
            knob(id("freq", i), "Freq Hz", {x + 4, 532, 100, 80}, cols[i]);
            knob(id("q", i), "Q", {x + 106, 532, 100, 80}, cols[i]);
        }
        const char* sw[] {"deess","comp","gate","lim","mono"};
        const char* sn[] {"De-Esser","Compressor","Gate","Limiter","Mono"};
        for (int i = 0; i < 5; ++i) toggle(sw[i], sn[i], {});
        const int tx[] {16, 186, 456, 626, 940};
        for (int i = 0; i < 5; ++i) toggles[5 + i]->setBounds(tx[i], 650, 100, 26);
        const char* kid[] {"dsThr","cThr","cRat","gThr","width","out"};
        const char* kn[] {"De-Ess dB","Comp dB","Ratio","Gate dB","Width","Salida dB"};
        const int kx[] {100, 280, 366, 540, 730, 840};
        for (int i = 0; i < 6; ++i) knob(kid[i], kn[i], {kx[i], 616, 84, 82}, cols[i % 5]);
        int n = 1; for (auto& pre : presets) presetBox.addItem(pre.name, n++);
        presetBox.setTextWhenNothingSelected("Elegir preset");
        presetBox.onChange = [this] { apply(presetBox.getSelectedId() - 1); };
        addAndMakeVisible(presetBox); presetBox.setBounds(610, 24, 270, 32);
        addAndMakeVisible(save); save.setBounds(892, 24, 90, 32);
        addAndMakeVisible(load); load.setBounds(992, 24, 90, 32);
        save.onClick = [this] { choose(true); }; load.onClick = [this] { choose(false); };
        addAndMakeVisible(splash); splash.setBounds(getLocalBounds());
        Component::SafePointer<Component> s(&splash);
        Timer::callAfterDelay(2500, [s] { if (s != nullptr) s->setVisible(false); });
        startTimerHz(30);
    }
    void apply(int i) {
        if (i < 0) return;
        const auto& r = presets[i];
        for (int b = 0; b < 5; ++b) graph.set(id("gain", b), r.g[b]);
        graph.set("freq1", r.f2); graph.set("freq3", r.f4); graph.set("cThr", r.cThr);
        graph.set("cRat", r.ratio); graph.set("dsThr", r.dsThr); graph.set("width", r.width);
        graph.set("comp", 1); graph.set("deess", 1);
    }
    void choose(bool saving) {
        chooser = std::make_unique<FileChooser>(saving ? "Guardar preset" : "Cargar preset", File(), "*.bveq");
        const int flags = saving ? FileBrowserComponent::saveMode | FileBrowserComponent::warnAboutOverwriting : FileBrowserComponent::openMode;
        chooser->launchAsync(flags | FileBrowserComponent::canSelectFiles, [this, saving](const FileChooser& fc) {
            auto f = fc.getResult();
            if (f == File()) return;
            MemoryBlock m;
            if (saving) { p.getStateInformation(m); f.withFileExtension("bveq").replaceWithData(m.getData(), m.getSize()); }
            else if (f.loadFileAsData(m)) p.setStateInformation(m.getData(), (int) m.getSize());
        });
    }
    void timerCallback() override {
        in = jmax(p.inPeak.load(), in * 0.85f); out = jmax(p.outPeak.load(), out * 0.85f);
        repaint(1042, 80, 50, 280); graph.repaint();
    }
    void paint(Graphics& g) override {
        g.setGradientFill(ColourGradient(Colour(0xff05050f), 0, 0, Colour(0xff1b0b36), 1100, 700, false));
        g.fillAll();
        g.setColour(Colours::white); g.setFont(FontOptions(30.0f, Font::bold));
        g.drawText("BACHATA VOCAL EQ PRO", 16, 10, 500, 36, Justification::left);
        g.setColour(cols[3]); g.setFont(FontOptions(14.0f));
        g.drawText(String::fromUTF8("Bachata Sound Studio. Tu voz, en otro nivel."), 16, 48, 500, 20, Justification::left);
        for (int i = 0; i < 5; ++i) { g.setColour(cols[i].withAlpha(0.18f)); g.fillRoundedRectangle(16.0f + i * 218, 368, 206, 246, 10); }
        const float lv[] {in, out};
        for (int i = 0; i < 2; ++i) {
            const float h = 260 * jlimit(0.0f, 1.0f, (Decibels::gainToDecibels(lv[i], -48.0f) + 48) / 48);
            g.setColour(lv[i] >= 1 ? Colours::red : cols[1]); g.fillRect(1046.0f + i * 22, 340 - h, 16.0f, h);
            g.setColour(Colours::white); g.drawText(i == 0 ? "IN" : "OUT", 1040 + i * 22, 342, 28, 18, Justification::centred);
        }
    }
};

struct Editor : AudioProcessorEditor
{
    LookAndFeel_V4 look; Content content;
    Editor(Proc& p) : AudioProcessorEditor(p), content(p) {
        content.setLookAndFeel(&look);
        addAndMakeVisible(content);
        setResizable(true, true); setResizeLimits(770, 490, 1650, 1050);
        getConstrainer()->setFixedAspectRatio(1100.0 / 700.0);
        setSize(1100, 700);
    }
    ~Editor() override { content.setLookAndFeel(nullptr); }
    void resized() override { content.setTransform(AffineTransform::scale(getWidth() / 1100.0f)); }
};

AudioProcessorEditor* Proc::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Proc(); }
