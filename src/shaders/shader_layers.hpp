#pragma once

// GPU-free state of user shader layers (milestone 0.4). A layer is a parsed user shader, a stage
// (Background: drawn behind the scene geometry; Post: applied to the HDR scene image before tone
// mapping), its inputs registered as parameters "shader/<name>/<input>", the packed uniform bytes
// for this frame, and a version bumped on every hot reload. The GPU side (rendering::ShaderStack)
// mirrors this by (id, version).

#include "core/error.hpp"
#include "core/file_watcher.hpp"
#include "core/time.hpp"
#include "params/parameter_set.hpp"
#include "shaders/shader_format.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace avgen::shaders {

// ADR-1935: Late runs after the temporal stage (on the image the temporal effects return) and before the post chain, so
// a warp there bends the figures, their temporal trails and the background together.
// ADR-3345: Surface is not a picture over the frame: it draws one model's surface (surface_shader.hpp).
// ADR-3394: Over is not a picture of the scene either: it redraws one layer of the 2D composition, over the finished frame.
enum class LayerStage : std::uint8_t { Background, Post, Late, Surface, Over };
const char* layerStageName(LayerStage stage);
Result<LayerStage> layerStageFromName(const std::string& name);

struct ShaderLayer {
    std::uint32_t id = 0;
    std::filesystem::path path;
    std::string name;             // parameter group: shader/<name>
    bool namedInProject = false;  // ADR-3186: the name was given (saved as "name"), not taken from the file's stem
    LayerStage stage = LayerStage::Background;
    bool enabled = true;
    // ADR-3345, stage Surface: the model it is on, and the material of it (empty = every material the model has).
    std::string node;
    std::string material;
    std::uint32_t source = 0;     // ADR-3394, stage Over: the id of the composition layer it reads
    std::uint64_t version = 1;    // bumped when the source changes (hot reload)
    ParsedShader parsed;          // last successfully parsed source
    InputsLayout layout;
    std::string moduleSource;     // generated WGSL (all passes share it)
    std::string parseError;       // non-empty when the latest file version failed to parse
    std::vector<params::IParameter*> inputParams; // one per input, in order (null while detached)
    // ADR-3390: how much of the layer shows (0..1): shader/<name>/opacity. Null for a surface shader and while detached.
    params::IParameter* opacityParam = nullptr;
    float keptOpacity = 1.0f;     // its base while the parameter is away (a reload, a scene swap)
    float opacity = 1.0f;         // this frame's; `update` writes it
    // Whether this frame draws it at all. At opacity 0 no pass of it runs.
    [[nodiscard]] bool shown() const { return enabled && !untried && opacity > 0.0f; }
    // ADR-3500: it came with somebody else's project and has not had its short timed run yet. Nothing of it is drawn.
    bool untried = false;
    std::vector<std::vector<float>> savedValues;   // base values captured by detach()
    std::vector<std::uint8_t> packedInputs;       // this frame's uniform bytes
    StdUniforms std;                              // this frame's standard uniforms (pass fields patched by GPU side)
};

class ShaderLayerSet {
public:
    ShaderLayerSet(params::ParameterSet& params, double watchIntervalSeconds = 0.25);

    // Parses the file and registers its inputs. Returns the layer id. `name` (ADR-3186) names the layer and its
    // parameter group; empty takes it from the file's stem (made unique).
    Result<std::uint32_t> add(const std::filesystem::path& path, LayerStage stage, const std::string& name = {});
    // ADR-3186: points a layer at another file (a new version of its source). Inputs that keep their name and type
    // keep their values; the rest start at their defaults. On a parse failure the layer is unchanged.
    Result<void> repath(std::uint32_t id, const std::filesystem::path& path);
    // ADR-3390: where a layer's fade is: shader/<name>/opacity, or .../layerOpacity when the shader has an input of its
    // own called opacity, which keeps its path and its meaning.
    [[nodiscard]] static std::string opacityPath(const std::string& name, const ShaderDescription& description);
    // ADR-3186: puts the layers in this order (ids not listed keep their place after the listed ones).
    void reorder(const std::vector<std::uint32_t>& ids);
    [[nodiscard]] ShaderLayer* findByName(const std::string& name);
    // The name a file would get with no name given: its stem with '/', ' ' and '.' made '_' (before uniqueness).
    [[nodiscard]] static std::string defaultName(const std::filesystem::path& path);
    bool remove(std::uint32_t id);
    void clear();
    [[nodiscard]] ShaderLayer* find(std::uint32_t id);
    [[nodiscard]] const std::vector<std::unique_ptr<ShaderLayer>>& layers() const { return layers_; }
    [[nodiscard]] std::size_t size() const { return layers_.size(); }
    bool move(std::uint32_t id, int delta); // reorder (post chain order matters)

    // Per frame: polls the watcher (reloading changed files), then packs inputs from the
    // parameters' finals and stores the standard uniforms (time/audio/beat) for every layer.
    void update(const FrameTime& time, const StdUniforms& base);
    // Forces a re-parse of one layer (UI "reload" button). Keeps the old module on failure.
    Result<void> reload(std::uint32_t id);
    [[nodiscard]] std::size_t reloadsThisSession() const { return reloads_; }

    [[nodiscard]] nlohmann::json toJson() const;
    // Replaces the layers from JSON ("shaders": [{"path", "stage", "enabled"}]); missing files are
    // skipped with a warning so a project still loads.
    Result<void> fromJson(const nlohmann::json& j);

    // Scene swaps clear the parameter set: call detach() before the clear (captures values and
    // forgets the pointers) and reattach() afterwards (re-registers with the captured values).
    void detach();
    void reattach();

private:
    Result<void> parseInto(ShaderLayer& layer, bool keepValues);
    void registerInputs(ShaderLayer& layer, const std::vector<std::vector<float>>* previousValues);
    void unregisterInputs(ShaderLayer& layer);
    std::string uniqueName(const std::string& base) const;

    params::ParameterSet& params_;
    FileWatcher watcher_;
    std::vector<std::unique_ptr<ShaderLayer>> layers_;
    std::uint32_t nextId_ = 1;
    std::size_t reloads_ = 0;
};

} // namespace avgen::shaders
