// Beat This! on Core ML. The model is the converted network only: the front end, chunking and peak picking are C++ in
// beat_this.cpp and beat_this_frontend.cpp, so this file does nothing but run one chunk.

#include "music/providers/beat_this_frontend.hpp"
#include "music/providers/beat_this_model.hpp"

#import <CoreML/CoreML.h>
#import <Foundation/Foundation.h>

#include <cstring>

namespace avgen::music::providers::beat_this {

namespace {

class CoreMlFrameModel final : public FrameModel {
public:
    CoreMlFrameModel(MLModel* model, ModelIdentity identity) : model_(model), identity_(std::move(identity)) {}

    Outcome<void> predict(std::span<const float> spect, std::span<float> beat, std::span<float> down) override {
        @autoreleasepool {
            NSError* error = nil;
            NSArray<NSNumber*>* shape = @[ @1, @(kChunkFrames), @(kMels) ];
            MLMultiArray* input = [[MLMultiArray alloc] initWithShape:shape dataType:MLMultiArrayDataTypeFloat32 error:&error];
            if (input == nil) {
                return unavailable(std::string("Core ML could not make an input: ") + describe(error));
            }
            std::memcpy(input.dataPointer, spect.data(), spect.size() * sizeof(float));
            MLDictionaryFeatureProvider* features =
                [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"spect" : input} error:&error];
            if (features == nil) {
                return unavailable(std::string("Core ML could not wrap the input: ") + describe(error));
            }
            id<MLFeatureProvider> out = [model_ predictionFromFeatures:features error:&error];
            if (out == nil) {
                return unavailable(std::string("Core ML prediction failed: ") + describe(error));
            }
            if (!copy(out, @"beat", beat) || !copy(out, @"downbeat", down)) {
                return unavailable("Core ML gave an output of an unexpected shape");
            }
        }
        return {};
    }

    const ModelIdentity& identity() const override { return identity_; }

private:
    static std::string describe(NSError* e) {
        return e == nil ? std::string("unknown error") : std::string([[e localizedDescription] UTF8String]);
    }

    // Reads an output as float32 whatever its storage, through the strides it reports.
    static bool copy(id<MLFeatureProvider> out, NSString* name, std::span<float> dst) {
        MLMultiArray* a = [out featureValueForName:name].multiArrayValue;
        if (a == nil || static_cast<std::size_t>(a.count) != dst.size()) {
            return false;
        }
        const std::size_t n = dst.size();
        const std::size_t stride = static_cast<std::size_t>([a.strides.lastObject integerValue]);
        if (a.dataType == MLMultiArrayDataTypeFloat32) {
            const auto* p = static_cast<const float*>(a.dataPointer);
            for (std::size_t i = 0; i < n; ++i) {
                dst[i] = p[i * stride];
            }
            return true;
        }
        for (std::size_t i = 0; i < n; ++i) { // Float16 or Double: let Core ML convert one value at a time
            dst[i] = [a objectAtIndexedSubscript:static_cast<NSInteger>(i)].floatValue;
        }
        return true;
    }

    MLModel* model_;
    ModelIdentity identity_;
};

} // namespace

Outcome<std::unique_ptr<FrameModel>> loadCoreMlModel(const ModelFolder& folder, ComputeChoice compute) {
    @autoreleasepool {
        NSError* error = nil;
        MLModelConfiguration* config = [[MLModelConfiguration alloc] init];
        // The GPU's half precision overflows in this network; a float16 file therefore never runs there.
        config.computeUnits = compute == ComputeChoice::CpuOnly                 ? MLComputeUnitsCPUOnly
                              : compute == ComputeChoice::CpuAndNeuralEngine    ? MLComputeUnitsCPUAndNeuralEngine
                              : folder.identity.precision == "16"               ? MLComputeUnitsCPUAndNeuralEngine
                                                                                : MLComputeUnitsAll;
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:folder.compiled.c_str()] isDirectory:YES];
        MLModel* model = [MLModel modelWithContentsOfURL:url configuration:config error:&error];
        if (model == nil) {
            return unavailable(std::string("Core ML could not load the Beat This! model: ") +
                               (error == nil ? "unknown error" : [[error localizedDescription] UTF8String]));
        }
        return std::unique_ptr<FrameModel>(new CoreMlFrameModel(model, folder.identity));
    }
}

} // namespace avgen::music::providers::beat_this
