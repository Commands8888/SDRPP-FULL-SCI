#include <imgui.h>
#include <imgui_internal.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <config.h>
#include <core.h>
#include <signal_path/signal_path.h>
#include <radio_interface.h>
#include <utils/flog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "iq_notch_bank.h"

ConfigManager config;

namespace {

    struct NotchUI {
        bool enabled = false;
        float centerHz = 0.0f;
        float widthHz = 250.0f;
        float depthDb = 50.0f;
        ImVec4 color = ImVec4(0.98f, 0.38f, 0.12f, 1.0f);
    };

    struct RadioBank {
        explicit RadioBank(const std::string& radioName) : name(radioName) {
            notches[0].color = ImVec4(0.98f, 0.34f, 0.12f, 1.0f);
            notches[1].color = ImVec4(1.00f, 0.58f, 0.12f, 1.0f);
            notches[2].color = ImVec4(0.94f, 0.72f, 0.18f, 1.0f);
            notches[3].color = ImVec4(0.92f, 0.28f, 0.22f, 1.0f);
            notches[4].color = ImVec4(0.78f, 0.42f, 0.18f, 1.0f);
        }

        std::string name;
        std::unique_ptr<sci_iq_notch::IQNotchProcessor> processor;
        std::array<NotchUI, sci_iq_notch::IQNotchProcessor::NOTCH_COUNT> notches;
        bool addedToIF = false;
        bool ifChainEnabled = false;
        float sampleRate = 48000.0f;
        float passbandHz = 20000.0f;
        double centerOffset = 0.0;
    };

    enum class DragMode {
        CENTER,
        LEFT_EDGE,
        RIGHT_EDGE
    };

    struct DragState {
        bool active = false;
        std::string radioName;
        int notchIndex = -1;
        DragMode mode = DragMode::CENTER;
        float startMouseX = 0.0f;
        double startPixelToFreqRatio = 0.0;
        float startCenterHz = 0.0f;
        float startWidthHz = 0.0f;
    };

}

class SCIIQNotchBankModule final : public ModuleManager::Instance {
public:
    explicit SCIIQNotchBankModule(std::string name) : name(std::move(name)) {
        gui::menu.registerEntry(this->name, menuHandler, this, this);

        fftDrawHandler.ctx = this;
        fftDrawHandler.handler = fftDraw;
        fftInputHandler.ctx = this;
        fftInputHandler.handler = fftInput;
    }

    ~SCIIQNotchBankModule() override {
        disable();
        gui::menu.removeEntry(name);
    }

    void postInit() override {
        ready = true;
        updateBindings();
    }

    void enable() override {
        enabled = true;
        updateBindings();
    }

    void disable() override {
        enabled = false;
        updateBindings();
    }

    bool isEnabled() override {
        return enabled;
    }

private:
    static void menuHandler(void* ctx) {
        ((SCIIQNotchBankModule*)ctx)->drawMenu();
    }

    static void fftDraw(ImGui::WaterFall::FFTRedrawArgs args, void* ctx) {
        ((SCIIQNotchBankModule*)ctx)->drawNotchOverlays(args);
    }

    static void fftInput(ImGui::WaterFall::InputHandlerArgs args, void* ctx) {
        ((SCIIQNotchBankModule*)ctx)->processNotchInput(args);
    }

    void updateBindings() {
        if (!ready || enabled == bindings) { return; }

        if (enabled) {
            gui::waterfall.onFFTRedraw.bindHandler(&fftDrawHandler);
            gui::waterfall.onInputProcess.bindHandler(&fftInputHandler);

            const auto radioNames = core::modComManager.findInterfaces("radio");
            for (const auto& radioName : radioNames) { attachRadio(radioName); }

            instanceCreatedHandler.ctx = this;
            instanceCreatedHandler.handler = [](std::string instanceName, void* ctx) {
                SCIIQNotchBankModule* self = (SCIIQNotchBankModule*)ctx;
                if (core::moduleManager.getInstanceModuleName(instanceName) == "radio") {
                    self->attachRadio(instanceName);
                }
            };
            core::moduleManager.onInstanceCreated.bindHandler(&instanceCreatedHandler);

            instanceDeleteHandler.ctx = this;
            instanceDeleteHandler.handler = [](std::string instanceName, void* ctx) {
                ((SCIIQNotchBankModule*)ctx)->detachRadio(instanceName);
            };
            core::moduleManager.onInstanceDelete.bindHandler(&instanceDeleteHandler);
            bindings = true;
        }
        else {
            gui::waterfall.onFFTRedraw.unbindHandler(&fftDrawHandler);
            gui::waterfall.onInputProcess.unbindHandler(&fftInputHandler);
            core::moduleManager.onInstanceCreated.unbindHandler(&instanceCreatedHandler);
            core::moduleManager.onInstanceDelete.unbindHandler(&instanceDeleteHandler);

            std::vector<std::string> names;
            names.reserve(radios.size());
            for (const auto& entry : radios) { names.push_back(entry.first); }
            for (const auto& radioName : names) { detachRadio(radioName); }
            bindings = false;
        }
    }

    void loadRadioSettings(RadioBank& bank) {
        config.acquire();
        if (config.conf.contains("radios") &&
            config.conf["radios"].contains(bank.name) &&
            config.conf["radios"][bank.name].contains("notches") &&
            config.conf["radios"][bank.name]["notches"].is_array()) {
            const json& saved = config.conf["radios"][bank.name]["notches"];
            for (size_t i = 0; i < bank.notches.size() && i < saved.size(); ++i) {
                if (!saved[i].is_object()) { continue; }
                NotchUI& notch = bank.notches[i];
                notch.enabled = saved[i].value("enabled", notch.enabled);
                notch.centerHz = saved[i].value("centerHz", notch.centerHz);
                notch.widthHz = saved[i].value("widthHz", notch.widthHz);
                notch.depthDb = saved[i].value("depthDb", notch.depthDb);
                if (saved[i].contains("color") && saved[i]["color"].is_array() &&
                    saved[i]["color"].size() >= 3) {
                    notch.color.x = saved[i]["color"][0].get<float>();
                    notch.color.y = saved[i]["color"][1].get<float>();
                    notch.color.z = saved[i]["color"][2].get<float>();
                }
            }
        }
        config.release();
    }

    void saveRadioSettings(const RadioBank& bank) {
        json saved = json::array();
        for (const NotchUI& notch : bank.notches) {
            saved.push_back({
                {"enabled", notch.enabled},
                {"centerHz", notch.centerHz},
                {"widthHz", notch.widthHz},
                {"depthDb", notch.depthDb},
                {"color", { notch.color.x, notch.color.y, notch.color.z }}
            });
        }

        config.acquire();
        config.conf["radios"][bank.name]["notches"] = saved;
        config.release(true);
    }

    void applyNotch(RadioBank& bank, int index) {
        NotchUI& notch = bank.notches[index];
        bank.processor->setNotch(index, notch.enabled, notch.centerHz,
                                 notch.widthHz, notch.depthDb);
        syncChainState(bank);
    }

    void syncChainState(RadioBank& bank) {
        if (!bank.addedToIF) { return; }

        bool anyTargetEnabled = false;
        for (const NotchUI& notch : bank.notches) {
            if (notch.enabled && notch.depthDb > 0.01f) {
                anyTargetEnabled = true;
                break;
            }
        }

        if (anyTargetEnabled && !bank.ifChainEnabled) {
            if (core::modComManager.callInterface(
                    bank.name, RADIO_IFACE_CMD_ENABLE_IN_IFCHAIN,
                    bank.processor.get(), nullptr)) {
                bank.ifChainEnabled = true;
            }
        }
        else if (!anyTargetEnabled && bank.ifChainEnabled && bank.processor->isIdle()) {
            core::modComManager.callInterface(
                bank.name, RADIO_IFACE_CMD_DISABLE_IN_IFCHAIN,
                bank.processor.get(), nullptr);
            bank.ifChainEnabled = false;
        }
    }

    void attachRadio(const std::string& radioName) {
        if (radios.find(radioName) != radios.end()) { return; }

        auto bank = std::make_unique<RadioBank>(radioName);
        bank->processor = std::make_unique<sci_iq_notch::IQNotchProcessor>();
        loadRadioSettings(*bank);

        double sampleRate = 48000.0;
        if (core::modComManager.callInterface(
                radioName, RADIO_IFACE_CMD_GET_IF_SAMPLE_RATE, nullptr, &sampleRate) &&
            std::isfinite(sampleRate) && sampleRate > 0.0) {
            bank->sampleRate = (float)sampleRate;
        }
        bank->processor->setSampleRate(bank->sampleRate);

        for (int i = 0; i < (int)bank->notches.size(); ++i) {
            const NotchUI& notch = bank->notches[i];
            bank->processor->setNotch(i, notch.enabled, notch.centerHz,
                                     notch.widthHz, notch.depthDb);
        }

        bank->addedToIF = core::modComManager.callInterface(
            radioName, RADIO_IFACE_CMD_ADD_TO_IFCHAIN,
            bank->processor.get(), nullptr);

        if (!bank->addedToIF) {
            flog::error("[SCI IQ Notch Bank] Could not attach to radio {0}", radioName);
            return;
        }

        RadioBank* raw = bank.get();
        radios.emplace(radioName, std::move(bank));
        syncChainState(*raw);
        flog::info("[SCI IQ Notch Bank] Attached to radio {0}", radioName);
    }

    void detachRadio(const std::string& radioName) {
        auto it = radios.find(radioName);
        if (it == radios.end()) { return; }

        RadioBank& bank = *it->second;
        if (bank.addedToIF) {
            core::modComManager.callInterface(
                radioName, RADIO_IFACE_CMD_REMOVE_FROM_IFCHAIN,
                bank.processor.get(), nullptr);
        }
        radios.erase(it);
        if (drag.active && drag.radioName == radioName) { drag = DragState {}; }
    }

    void refreshRadioRates() {
        for (auto& [radioName, bankPtr] : radios) {
            RadioBank& bank = *bankPtr;
            double sampleRate = bank.sampleRate;
            if (core::modComManager.callInterface(
                    radioName, RADIO_IFACE_CMD_GET_IF_SAMPLE_RATE, nullptr, &sampleRate) &&
                std::isfinite(sampleRate) && sampleRate > 0.0) {
                bank.sampleRate = (float)sampleRate;
                bank.processor->setSampleRate(bank.sampleRate);
            }

            auto vfo = gui::waterfall.vfos.find(radioName);
            if (vfo != gui::waterfall.vfos.end()) {
                bank.passbandHz = (float)std::max(10.0, vfo->second->bandwidth);
                bank.centerOffset = vfo->second->centerOffset;
            }
            syncChainState(bank);
        }
    }

    float maxNotchWidth(const RadioBank& bank) const {
        const float rateLimit = bank.sampleRate * 0.40f;
        return std::max(10.0f, std::min(bank.passbandHz, rateLimit));
    }

    void clampNotchToPassband(RadioBank& bank, int index) {
        NotchUI& notch = bank.notches[index];
        if (!std::isfinite(notch.centerHz)) { notch.centerHz = 0.0f; }
        if (!std::isfinite(notch.widthHz)) { notch.widthHz = 250.0f; }
        if (!std::isfinite(notch.depthDb)) { notch.depthDb = 50.0f; }
        notch.widthHz = std::clamp(notch.widthHz, 10.0f, maxNotchWidth(bank));

        const float halfBand = std::max(5.0f, bank.passbandHz * 0.5f);
        const float halfNotch = notch.widthHz * 0.5f;
        const float minCenter = -halfBand + halfNotch;
        const float maxCenter = halfBand - halfNotch;
        notch.centerHz = (minCenter <= maxCenter)
            ? std::clamp(notch.centerHz, minCenter, maxCenter)
            : 0.0f;
    }

    void drawMenu() {
        refreshRadioRates();

        if (radios.empty()) {
            ImGui::TextUnformatted("No radio instances are currently available.");
            return;
        }

        ImGui::TextUnformatted("Five independent IQ-domain band-reject filters per radio.");
        ImGui::TextWrapped("Drag a bar in the FFT to move its center; drag either edge to change its width.");
        ImGui::Separator();

        for (auto& [radioName, bankPtr] : radios) {
            RadioBank& bank = *bankPtr;
            ImGui::PushID(radioName.c_str());

            const std::string title = "Radio: " + radioName;
            if (ImGui::CollapsingHeader(title.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::Text("IF sample rate: %.0f Hz", bank.sampleRate);
                ImGui::Text("Selected passband: %.0f Hz", bank.passbandHz);

                for (int i = 0; i < (int)bank.notches.size(); ++i) {
                    NotchUI& notch = bank.notches[i];
                    ImGui::PushID(i);

                    const std::string label = "Notch " + std::to_string(i + 1);
                    if (ImGui::TreeNode(label.c_str())) {
                        bool changed = ImGui::Checkbox("Enabled", &notch.enabled);

                        if (!notch.enabled) { style::beginDisabled(); }
                        ImGui::SetNextItemWidth(-1.0f);
                        changed |= ImGui::InputFloat("Center offset (Hz)", &notch.centerHz, 10.0f, 100.0f, "%.1f");
                        ImGui::SetNextItemWidth(-1.0f);
                        changed |= ImGui::InputFloat("Width (Hz)", &notch.widthHz, 10.0f, 100.0f, "%.1f");
                        ImGui::SetNextItemWidth(-1.0f);
                        changed |= ImGui::SliderFloat("Depth (dB)", &notch.depthDb, 0.0f, 100.0f, "%.1f dB");
                        if (!notch.enabled) { style::endDisabled(); }

                        changed |= ImGui::ColorEdit3("Marker color", &notch.color.x);

                        if (changed) {
                            notch.widthHz = std::clamp(notch.widthHz, 10.0f, maxNotchWidth(bank));
                            notch.depthDb = std::clamp(notch.depthDb, 0.0f, 100.0f);
                            clampNotchToPassband(bank, i);
                            applyNotch(bank, i);
                            saveRadioSettings(bank);
                        }

                        ImGui::TreePop();
                    }
                    ImGui::PopID();
                }
            }

            ImGui::PopID();
        }
    }

    bool getMarkerGeometry(const RadioBank& bank, int index,
                           const ImGui::WaterFall::FFTRedrawArgs& args,
                           float& centerX, float& leftX, float& rightX,
                           double& absoluteFrequency) const {
        const NotchUI& notch = bank.notches[index];
        absoluteFrequency = gui::waterfall.getCenterFrequency() +
                            bank.centerOffset + notch.centerHz;
        const double x = (double)args.min.x +
                         (absoluteFrequency - args.lowFreq) * args.freqToPixelRatio;
        if (!std::isfinite(x) || x < (double)args.min.x - 100.0 ||
            x > (double)args.max.x + 100.0) {
            return false;
        }

        centerX = (float)x;
        // Keep separate center/edge hit targets even when the true notch is
        // narrower than a few screen pixels. The tooltip still reports the
        // exact configured width; only the draggable overlay is widened.
        const float halfPixels = std::max(
            8.0f, (float)(notch.widthHz * 0.5 * args.freqToPixelRatio));
        leftX = centerX - halfPixels;
        rightX = centerX + halfPixels;
        return rightX >= args.min.x && leftX <= args.max.x;
    }

    void drawNotchOverlays(const ImGui::WaterFall::FFTRedrawArgs& args) {
        refreshRadioRates();

        const std::string radioName = gui::waterfall.selectedVFO;
        auto it = radios.find(radioName);
        if (it == radios.end() || !args.window) { return; }

        RadioBank& bank = *it->second;
        auto vfo = gui::waterfall.vfos.find(radioName);
        if (vfo == gui::waterfall.vfos.end()) { return; }

        for (int i = 0; i < (int)bank.notches.size(); ++i) {
            float centerX, leftX, rightX;
            double absoluteFrequency;
            if (!getMarkerGeometry(bank, i, args, centerX, leftX, rightX,
                                   absoluteFrequency)) {
                continue;
            }

            const NotchUI& notch = bank.notches[i];
            const float alpha = notch.enabled ? 0.30f : 0.09f;
            const ImU32 fill = ImGui::ColorConvertFloat4ToU32(
                ImVec4(notch.color.x, notch.color.y, notch.color.z, alpha));
            const ImU32 edge = ImGui::ColorConvertFloat4ToU32(
                ImVec4(notch.color.x, notch.color.y, notch.color.z,
                       notch.enabled ? 0.95f : 0.40f));

            const float clippedLeft = std::max(leftX, args.min.x);
            const float clippedRight = std::min(rightX, args.max.x);
            const ImVec2 barMin(clippedLeft, args.min.y + 1.0f);
            const ImVec2 barMax(clippedRight, args.max.y);
            args.window->DrawList->AddRectFilled(barMin, barMax, fill);
            args.window->DrawList->AddLine(ImVec2(centerX, args.min.y),
                                           ImVec2(centerX, args.max.y), edge, 1.5f);
            args.window->DrawList->AddLine(ImVec2(clippedLeft, args.min.y),
                                           ImVec2(clippedLeft, args.max.y), edge, 1.0f);
            args.window->DrawList->AddLine(ImVec2(clippedRight, args.min.y),
                                           ImVec2(clippedRight, args.max.y), edge, 1.0f);

            if (ImGui::IsMouseHoveringRect(barMin, barMax)) {
                ImGui::SetTooltip(
                    "Notch %d\nCenter offset: %.3f Hz\nRF center: %.3f Hz\nWidth: %.1f Hz\nDepth: %.1f dB\nDrag center to move; drag an edge to resize.",
                    i + 1, (double)notch.centerHz, absoluteFrequency,
                    (double)notch.widthHz, (double)notch.depthDb);
            }
        }
    }

    void processNotchInput(const ImGui::WaterFall::InputHandlerArgs& args) {
        const ImVec2 mouse = ImGui::GetMousePos();

        // If released outside the waterfall window, close the stale drag on the next click.
        if (drag.active && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            auto old = radios.find(drag.radioName);
            if (old != radios.end()) { saveRadioSettings(*old->second); }
            drag = DragState {};
        }

        if (drag.active) {
            auto it = radios.find(drag.radioName);
            if (it != radios.end()) {
                RadioBank& bank = *it->second;

                if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    const double deltaHz = (mouse.x - drag.startMouseX) *
                                           drag.startPixelToFreqRatio;
                    NotchUI& notch = bank.notches[drag.notchIndex];
                    const float maxWidth = maxNotchWidth(bank);
                    const float initialLeft = drag.startCenterHz - drag.startWidthHz * 0.5f;
                    const float initialRight = drag.startCenterHz + drag.startWidthHz * 0.5f;

                    if (drag.mode == DragMode::CENTER) {
                        notch.centerHz = drag.startCenterHz + (float)deltaHz;
                    }
                    else if (drag.mode == DragMode::LEFT_EDGE) {
                        const float newLeft = initialLeft + (float)deltaHz;
                        notch.widthHz = std::clamp(initialRight - newLeft, 10.0f, maxWidth);
                        notch.centerHz = initialRight - notch.widthHz * 0.5f;
                    }
                    else {
                        const float newRight = initialRight + (float)deltaHz;
                        notch.widthHz = std::clamp(newRight - initialLeft, 10.0f, maxWidth);
                        notch.centerHz = initialLeft + notch.widthHz * 0.5f;
                    }

                    clampNotchToPassband(bank, drag.notchIndex);
                    applyNotch(bank, drag.notchIndex);
                    gui::waterfall.inputHandled = true;
                    return;
                }

                saveRadioSettings(bank);
            }
            drag = DragState {};
        }

        if (!ImGui::IsMouseHoveringRect(args.fftRectMin, args.fftRectMax)) { return; }

        auto it = radios.find(gui::waterfall.selectedVFO);
        if (it == radios.end()) { return; }

        RadioBank& bank = *it->second;
        for (int i = 0; i < (int)bank.notches.size(); ++i) {
            ImGui::WaterFall::FFTRedrawArgs geometry {};
            geometry.min = args.fftRectMin;
            geometry.max = args.fftRectMax;
            geometry.lowFreq = args.lowFreq;
            geometry.highFreq = args.highFreq;
            geometry.freqToPixelRatio = args.freqToPixelRatio;
            geometry.pixelToFreqRatio = args.pixelToFreqRatio;

            float centerX, leftX, rightX;
            double absoluteFrequency;
            if (!getMarkerGeometry(bank, i, geometry, centerX, leftX, rightX,
                                   absoluteFrequency)) {
                continue;
            }

            const float edgeHit = 6.0f;
            if (mouse.x < leftX - edgeHit || mouse.x > rightX + edgeHit) { continue; }

            if (std::fabs(mouse.x - leftX) <= edgeHit ||
                std::fabs(mouse.x - rightX) <= edgeHit) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            }
            else {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }

            if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left)) { continue; }

            drag.active = true;
            drag.radioName = bank.name;
            drag.notchIndex = i;
            drag.startMouseX = mouse.x;
            drag.startPixelToFreqRatio = args.pixelToFreqRatio;
            drag.startCenterHz = bank.notches[i].centerHz;
            drag.startWidthHz = bank.notches[i].widthHz;

            if (std::fabs(mouse.x - leftX) <= edgeHit) {
                drag.mode = DragMode::LEFT_EDGE;
            }
            else if (std::fabs(mouse.x - rightX) <= edgeHit) {
                drag.mode = DragMode::RIGHT_EDGE;
            }
            else {
                drag.mode = DragMode::CENTER;
            }

            gui::waterfall.inputHandled = true;
            return;
        }
    }

    std::string name;
    bool enabled = true;
    bool ready = false;
    bool bindings = false;

    std::unordered_map<std::string, std::unique_ptr<RadioBank>> radios;
    DragState drag;

    EventHandler<ImGui::WaterFall::FFTRedrawArgs> fftDrawHandler;
    EventHandler<ImGui::WaterFall::InputHandlerArgs> fftInputHandler;
    EventHandler<std::string> instanceCreatedHandler;
    EventHandler<std::string> instanceDeleteHandler;
};

SDRPP_MOD_INFO{
    /* Name:            */ "sci_iq_notch_bank",
    /* Description:     */ "Five-channel IQ notch filter bank",
    /* Author:          */ "SCI",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/sci_iq_notch_bank_config.json");
    config.load(json::object());
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SCIIQNotchBankModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (SCIIQNotchBankModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}