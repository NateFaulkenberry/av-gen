#include "ui/imgui_layer.hpp"
#include "ui/theme.hpp"
#include "ui/kit/fonts.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "platform/window.hpp"
#include "ui/kit/sized_columns.hpp"
#include "ui/kit/tree_state.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_wgpu.h>
#include <implot.h>

#include <system_error>

namespace avgen::ui {

Result<std::unique_ptr<ImGuiLayer>> ImGuiLayer::create(platform::Window& window, gpu::Context& context,
                                                       const std::filesystem::path& iniFile) {
    if (!context.hasSurface()) {
        return fail("ImGui requires a window surface");
    }
    std::unique_ptr<ImGuiLayer> layer(new ImGuiLayer());
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    kit::keepTreeStateInLayout(); // which headings are open, kept with the layout
    kit::keepColumnSizesInLayout(); // and where the dividers of a page were left
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    // ImGui owns the dock tree and the window geometry; avgen owns which panels are open
    // (ADR-076). Asked before the file is written, because the answer is "has this user ever
    // arranged the editor", and after the first save it is yes forever.
    if (iniFile.empty()) {
        io.IniFilename = nullptr;
    } else {
        std::error_code ec;
        std::filesystem::create_directories(iniFile.parent_path(), ec);
        layer->hadSavedLayout_ = std::filesystem::exists(iniFile, ec);
        layer->iniPath_ = iniFile.string();
        io.IniFilename = layer->iniPath_.c_str();
    }

    // SDL3 reports logical points on macOS; ImGui 1.92's dynamic fonts rasterise at the
    // framebuffer scale automatically, so styles and font sizes stay in points.
    const float scale = window.pixelScale();
    // ADR-2291: the theme sets `style.FontSizeBase` (13 pt) BEFORE any font is added, then the interface faces
    // (Inter, JetBrains Mono, the Lucide icons) go into the atlas.
    ui::applyTheme(app::AppearanceTheme::System);
    (void)kit::loadFonts();

    if (!ImGui_ImplSDL3_InitForOther(window.handle())) {
        return fail("ImGui_ImplSDL3_InitForOther failed");
    }
    ImGui_ImplWGPU_InitInfo info;
    info.Device = context.device().Get();
    info.NumFramesInFlight = 3;
    info.RenderTargetFormat = static_cast<WGPUTextureFormat>(context.surfaceFormat());
    info.DepthStencilFormat = WGPUTextureFormat_Undefined;
    if (!ImGui_ImplWGPU_Init(&info)) {
        return fail("ImGui_ImplWGPU_Init failed");
    }
    layer->context_ = &context;
    layer->initialised_ = true;
    log::info("ImGui {} + ImPlot ready (scale {:.2f})", IMGUI_VERSION, scale);
    return layer;
}

void ImGuiLayer::applyTheme(app::AppearanceTheme theme) {
    // A theme is written into `ImGui::GetStyle()`, which needs a context, and a headless run never
    // makes one -- `init` is only called when there is a window. Applying one anyway dereferenced a
    // null `GImGui` and took down every `--headless` render, the `--render` batch path and
    // `tools/review_frames.py` with it. Guarded here rather than at the call site so the layer is
    // safe for any caller: "style a UI that does not exist" is this class's business to refuse.
    if (!initialised_) {
        return;
    }
    ui::applyTheme(theme);
}

ImGuiLayer::~ImGuiLayer() {
    if (initialised_) {
        ImGui_ImplWGPU_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }
}

void ImGuiLayer::forgetCachedTextures() {
    // There is no finer-grained call. The backend rebuilds the pipeline and re-uploads the font
    // atlas from ImGui_ImplWGPU_NewFrame, which is the very next thing this layer does.
    ImGui_ImplWGPU_InvalidateDeviceObjects();
}

void ImGuiLayer::processEvent(const SDL_Event& event) { ImGui_ImplSDL3_ProcessEvent(&event); }

void ImGuiLayer::newFrame() {
    ImGui_ImplWGPU_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    // ADR-2696: lay the frame out at the size of the surface it will be drawn into, not the window's size now. A
    // resize that lands after this frame's surface was configured (the late event poll) would otherwise give a frame
    // laid out for the new, larger window drawn into the old, smaller swapchain image: the backend's viewport and
    // scissors then fall outside the image, the command buffer is invalid, and the GPU errors it raises are charged to
    // whatever is counting them next (a Render job's start). The window's own size catches up next frame.
    if (context_ != nullptr && context_->surfaceWidth() > 0 && context_->surfaceHeight() > 0) {
        ImGuiIO& io = ImGui::GetIO();
        if (io.DisplayFramebufferScale.x > 0.0f && io.DisplayFramebufferScale.y > 0.0f) {
            io.DisplaySize = ImVec2(static_cast<float>(context_->surfaceWidth()) / io.DisplayFramebufferScale.x,
                                    static_cast<float>(context_->surfaceHeight()) / io.DisplayFramebufferScale.y);
        }
    }
    // ADR-2691: the Studio E2E suite's pointer, after the backend's own (which reads the OS cursor while the window is
    // focused), so the scripted position is the one this frame uses.
    if (afterBackendFrame) {
        afterBackendFrame();
    }
    // The groups of a floating window are drawn in here, and their dividers are the page's (kit::dockSpace has the rest).
    ImVec4& separator = ImGui::GetStyle().Colors[ImGuiCol_Separator];
    const ImVec4 inMenus = separator;
    separator = ImGui::ColorConvertU32ToFloat4(ui::palette().divider);
    ImGui::NewFrame();
    separator = inMenus;
}

void ImGuiLayer::render(wgpu::CommandEncoder& encoder, const gpu::TargetView& target) {
    ImGui::Render();
    wgpu::RenderPassColorAttachment color{};
    color.view = target.view;
    color.loadOp = wgpu::LoadOp::Load;
    color.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor pass{};
    pass.label = "ui-pass";
    pass.colorAttachmentCount = 1;
    pass.colorAttachments = &color;
    wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
    ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), rp.Get());
    rp.End();
}

bool ImGuiLayer::wantsKeyboard() const { return ImGui::GetIO().WantCaptureKeyboard; }
bool ImGuiLayer::wantsTextInput() const { return ImGui::GetIO().WantTextInput; }
bool ImGuiLayer::itemActive() const { return ImGui::IsAnyItemActive(); }
bool ImGuiLayer::popupOpen() const {
    return ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}
bool ImGuiLayer::wantsMouse() const { return ImGui::GetIO().WantCaptureMouse; }

} // namespace avgen::ui
