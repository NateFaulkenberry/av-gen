// PROOF TOOL (character animation research). Where the engine puts every joint of a clip, frame by frame, as CSV, so a clip made
// in another program can be compared with what the engine plays. CPU only. Delete it or fold it into avgen_motion with the plan.
//   avgen_clip_joints <file.glb> <clip> <fps> > out.csv
#include "assets/gltf_loader.hpp"
#include "scene/animation.hpp"
#include "scene/scene.hpp"
#include "scene/skeleton.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace avgen;
    if (argc < 4) {
        std::fprintf(stderr, "avgen_clip_joints <file.glb> <clip> <fps>\n");
        return 1;
    }
    scene::Scene scene;
    assets::GltfLoadOptions options;
    options.loadImages = false;
    const auto loaded = assets::loadGltf(argv[1], scene, options);
    if (!loaded || scene.rigs.empty()) {
        std::fprintf(stderr, "no rig: %s\n", loaded ? argv[1] : loaded.error().message.c_str());
        return 1;
    }
    const scene::SkinnedRig& rig = scene.rigs.front();
    const double fps = std::atof(argv[3]);
    for (const scene::AnimationClip& clip : rig.clips) {
        std::fprintf(stderr, "clip %s start %.4f length %.4f\n", clip.name.c_str(), clip.start, clip.length());
        if (clip.name != argv[2]) {
            continue;
        }
        const int frames = static_cast<int>(clip.length() * fps + 0.5) + 1;
        scene::Pose pose = scene::restPose(rig.skeleton);
        std::vector<glm::mat4> model;
        for (int f = 0; f < frames; ++f) {
            scene::setRestPose(rig.skeleton, pose);
            scene::sampleClip(clip, clip.start + static_cast<float>(f / fps), pose);
            scene::poseToModel(rig.skeleton, pose, model);
            for (std::size_t j = 0; j < model.size(); ++j) {
                const glm::mat4& m = model[j];
                std::printf("%d,%s,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n", f, rig.skeleton.joints[j].name.c_str(), m[3].x, m[3].y, m[3].z,
                            m[1].x, m[1].y, m[1].z);
            }
        }
    }
    return 0;
}
