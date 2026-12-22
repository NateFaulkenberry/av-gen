#pragma once

// Stand-ins for what the graph tools read from an installed Designer, written here from the formats' shapes (none of
// Adobe's text): the Python API reference's node entries and a few library packages. And small graphs to edit.

#include <filesystem>
#include <fstream>
#include <string>

namespace designer_fixtures {

namespace fs = std::filesystem;

inline void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

inline const char* kReference = R"(sbs::compositing
================

Definitions:
------------
[1/5] 'sbs::compositing::blend'
###############################
   * Label: 'Blend'
   * Description: 'Combines two images using a blending mode and an optional mask.'
   * SDPropertyCategory = 'Input'
      * '$outputsize' = SDValueInt2(int2(8,8))
         * Label: 'Output size'
         * Description: 'The <b>Output size</b> of the image.'
         * Types:
            * 'int2' (SDTypeInt2)

      * 'source' [CONNECTABLE, READ_ONLY]
         * Label: 'Foreground'
         * Description: 'Input 1 color or grayscale image'

      * 'destination' [CONNECTABLE, READ_ONLY, PRIMARY]
         * Label: 'Background'
         * Description: 'Input 2 color or grayscale image'

      * 'opacity' [CONNECTABLE, READ_ONLY]
         * Label: 'Opacity'
         * Description: 'Optional opacity input'

      * 'opacitymult' = SDValueFloat(float(1))
         * Label: 'Opacity'
         * Description: 'The <b>Opacity</b> parameter sets the transparency of the blend'

      * 'blendingmode' = SDValueEnum("sbs::compositing::blendingmode",0)
         * Label: 'Blending mode'
         * Description: 'The blending operation'

   * SDPropertyCategory = 'Output'
      * 'unique_filter_output' [CONNECTABLE, READ_ONLY]
         * Label: 'Output'

[2/5] 'sbs::compositing::levels'
################################
   * Label: 'Levels'
   * Description: 'Remaps the values of an image.'
   * SDPropertyCategory = 'Input'
      * 'input1' [CONNECTABLE, READ_ONLY, PRIMARY]
         * Label: 'Input'

      * 'levelinlow' = SDValueFloat4(float4(0,0,0,0))
         * Label: 'Level in low'

      * 'levelinhigh' = SDValueFloat4(float4(1,1,1,1))
         * Label: 'Level in high'

   * SDPropertyCategory = 'Output'
      * 'unique_filter_output' [CONNECTABLE, READ_ONLY]

[3/5] 'sbs::compositing::uniform'
#################################
   * Label: 'Uniform color'
   * Description: 'Makes an image of one color.'
   * SDPropertyCategory = 'Input'
      * 'colorswitch' = SDValueBool(bool(true))
         * Label: 'Color mode'

      * 'outputcolor' = SDValueFloat4(float4(0,0,0,1))
         * Label: 'Color'

      * 'tiling' = SDValueInt(int(0))
         * Label: 'Tiling'

   * SDPropertyCategory = 'Output'
      * 'unique_filter_output' [CONNECTABLE, READ_ONLY]

[4/5] 'sbs::compositing::pixelprocessor'
########################################
   * Label: 'Pixel Processor'
   * Description: 'Runs a function on every pixel.'
   * SDPropertyCategory = 'Input'
      * 'input1' [CONNECTABLE, READ_ONLY]

   * SDPropertyCategory = 'Output'
      * 'unique_filter_output' [CONNECTABLE, READ_ONLY]

[5/5] 'sbs::compositing::output'
################################
   * Label: 'Output'
   * Description: 'A graph output.'
   * SDPropertyCategory = 'Input'
      * 'inputNodeOutput' [CONNECTABLE, READ_ONLY]

Enumerations:
-------------
[1/1] 'sbs::compositing::blendingmode'
######################################
   * 'sbs::compositing::blendingmode' (SDTypeEnum)
      * int copy = SDValueInt(int(0))
         * Label: 'Copy'
         * Description: 'Copy'

      * int add = SDValueInt(int(1))
         * Label: 'Add (linear dodge)'
         * Description: 'Add (linear dodge)'

      * int multiply = SDValueInt(int(3))
         * Label: 'Multiply'
         * Description: 'Multiply'
)";

// A library package with one generator: no image input, one output, two settings.
inline const char* kCloudsPackage =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"noise_clouds_2\"/><formatVersion v=\"1.1.0.202601\"/>"
    "<content><graph><identifier v=\"clouds_2\"/><uid v=\"11\"/><graphtype v=\"texture_generator\"/><attributes>"
    "<category v=\"Noises\"/><label v=\"Clouds 2\"/><description v=\"A soft pattern of puffs.\"/></attributes><paraminputs>"
    "<paraminput><identifier v=\"scale\"/><uid v=\"12\"/><type v=\"16\"/><defaultValue><constantValueInt1 v=\"3\"/></defaultValue>"
    "<defaultWidget><name v=\"slider\"/><options><option><name v=\"min\"/><value v=\"1\"/></option><option><name v=\"max\"/>"
    "<value v=\"12\"/></option></options></defaultWidget></paraminput><paraminput><identifier v=\"disorder\"/><uid v=\"13\"/>"
    "<type v=\"256\"/><defaultValue><constantValueFloat1 v=\"0\"/></defaultValue><defaultWidget><name v=\"slider\"/><options/>"
    "</defaultWidget></paraminput></paraminputs><graphOutputs><graphoutput><identifier v=\"output\"/><uid v=\"14\"/>"
    "</graphoutput></graphOutputs><compNodes/></graph></content></package>\n";

// A library package with a filter: one image input, one setting, one output.
inline const char* kScanPackage =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"histogram_scan\"/><formatVersion v=\"1.1.0.202601\"/>"
    "<content><graph><identifier v=\"histogram_scan\"/><uid v=\"21\"/><graphtype v=\"texture_filter\"/><attributes>"
    "<category v=\"Adjustments\"/><label v=\"Histogram Scan\"/></attributes><paraminputs><paraminput><identifier v=\"Input_1\"/>"
    "<uid v=\"22\"/><isConnectable v=\"1\"/><type v=\"2\"/><defaultValue><constantValueFloat1 v=\"0\"/></defaultValue>"
    "<defaultWidget><name v=\"\"/><options/></defaultWidget></paraminput><paraminput><identifier v=\"Position\"/><uid v=\"23\"/>"
    "<type v=\"256\"/><defaultValue><constantValueFloat1 v=\"0.5\"/></defaultValue><defaultWidget><name v=\"slider\"/><options>"
    "<option><name v=\"min\"/><value v=\"0\"/></option><option><name v=\"max\"/><value v=\"1\"/></option></options>"
    "</defaultWidget></paraminput></paraminputs><graphOutputs><graphoutput><identifier v=\"Output\"/><uid v=\"24\"/>"
    "</graphoutput></graphOutputs><compNodes/></graph></content></package>\n";


// A library package whose generator has outputs ['output', 'direction_map'].
inline const char* kTwinPackage =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"twin\"/><formatVersion v=\"1.1.0.202601\"/>"
    "<content><graph><identifier v=\"twin\"/><uid v=\"31\"/><graphtype v=\"texture_generator\"/><attributes>"
    "<category v=\"Noises\"/><label v=\"twin\"/></attributes><paraminputs/><graphOutputs><graphoutput><identifier v=\"output\"/><uid v=\"40\"/></graphoutput><graphoutput><identifier v=\"direction_map\"/><uid v=\"41\"/></graphoutput></graphOutputs>"
    "<compNodes/></graph></content></package>\n";

// A library package whose generator has outputs ['first', 'second'].
inline const char* kPairPackage =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"pair\"/><formatVersion v=\"1.1.0.202601\"/>"
    "<content><graph><identifier v=\"pair\"/><uid v=\"31\"/><graphtype v=\"texture_generator\"/><attributes>"
    "<category v=\"Noises\"/><label v=\"pair\"/></attributes><paraminputs/><graphOutputs><graphoutput><identifier v=\"first\"/><uid v=\"40\"/></graphoutput><graphoutput><identifier v=\"second\"/><uid v=\"41\"/></graphoutput></graphOutputs>"
    "<compNodes/></graph></content></package>\n";

inline void writeResources(const fs::path& res) {
    put(res / "documentation" / "pythonapi" / "html" / "_sources" / "pythonapi" / "modules" / "sbs_compositing.rst.txt",
        kReference);
    put(res / "packages" / "noise_clouds_2.sbs", kCloudsPackage);
    put(res / "packages" / "histogram_scan.sbs", kScanPackage);
    put(res / "packages" / "twin.sbs", kTwinPackage);
    put(res / "packages" / "pair.sbs", kPairPackage);
}

// A graph to edit: a colour setting feeds a uniform colour node; a second uniform node feeds a blend; two outputs.
//   1200 uniform (outputcolor follows the setting `color`)  -> 1300 output `basecolor` (usage baseColor)
//   1400 uniform (grey)    1500 blend (source 1200, destination 1400, opacity unset) -> 1600 output `mixed`
inline std::string editGraph() {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"tint\"/><formatVersion v=\"1.1.0.202601\"/>"
           "<updaterVersion v=\"1.1.0.202601\"/><fileUID v=\"{00000000-0000-0000-0000-000000000001}\"/><versionUID v=\"0\"/>"
           "<dependencies/><content><graph><identifier v=\"tint\"/><uid v=\"1000\"/><graphtype v=\"material\"/>"
           "<paraminputs><paraminput><identifier v=\"color\"/><uid v=\"1001\"/><type v=\"2048\"/><defaultValue>"
           "<constantValueFloat4 v=\"0.6 0.3 0.2 1\"/></defaultValue><defaultWidget><name v=\"color\"/><options/></defaultWidget>"
           "</paraminput></paraminputs>"
           "<graphOutputs><graphoutput><identifier v=\"basecolor\"/><uid v=\"1100\"/><usages><usage><components v=\"RGBA\"/>"
           "<name v=\"baseColor\"/></usage></usages></graphoutput><graphoutput><identifier v=\"mixed\"/><uid v=\"1101\"/>"
           "</graphoutput></graphOutputs>"
           "<compNodes>"
           "<compNode><uid v=\"1200\"/><GUILayout><gpos v=\"-80 0 0\"/></GUILayout><compOutputs><compOutput><uid v=\"1201\"/>"
           "<comptype v=\"1\"/></compOutput></compOutputs><compImplementation><compFilter><filter v=\"uniform\"/><parameters>"
           "<parameter><name v=\"outputcolor\"/><paramValue><dynamicValue><rootnode v=\"1210\"/><paramNodes><paramNode>"
           "<uid v=\"1210\"/><function v=\"get_float4\"/><type v=\"2048\"/><funcDatas><funcData><name v=\"get_float4\"/>"
           "<constantValue><constantValueString v=\"color\"/></constantValue></funcData></funcDatas></paramNode></paramNodes>"
           "</dynamicValue></paramValue></parameter></parameters></compFilter></compImplementation></compNode>\n"
           "<compNode><uid v=\"1300\"/><connections><connection><identifier v=\"inputNodeOutput\"/><connRef v=\"1200\"/>"
           "<connRefOutput v=\"1201\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/></GUILayout>"
           "<compImplementation><compOutputBridge><output v=\"1100\"/></compOutputBridge></compImplementation></compNode>\n"
           "<compNode><uid v=\"1400\"/><GUILayout><gpos v=\"-80 100 0\"/></GUILayout><compOutputs><compOutput><uid v=\"1401\"/>"
           "<comptype v=\"1\"/></compOutput></compOutputs><compImplementation><compFilter><filter v=\"uniform\"/><parameters>"
           "<parameter><name v=\"outputcolor\"/><paramValue><constantValueFloat4 v=\"0.5 0.5 0.5 1\"/></paramValue></parameter>"
           "</parameters></compFilter></compImplementation></compNode>\n"
           "<compNode><uid v=\"1500\"/><connections><connection><identifier v=\"source\"/><connRef v=\"1200\"/>"
           "<connRefOutput v=\"1201\"/></connection><connection><identifier v=\"destination\"/><connRef v=\"1400\"/>"
           "<connRefOutput v=\"1401\"/></connection></connections><GUILayout><gpos v=\"100 100 0\"/></GUILayout><compOutputs>"
           "<compOutput><uid v=\"1501\"/><comptype v=\"1\"/></compOutput></compOutputs><compImplementation><compFilter>"
           "<filter v=\"blend\"/><parameters><parameter><name v=\"blendingmode\"/><paramValue><constantValueInt32 v=\"0\"/>"
           "</paramValue></parameter></parameters></compFilter></compImplementation></compNode>\n"
           "<compNode><uid v=\"1600\"/><connections><connection><identifier v=\"inputNodeOutput\"/><connRef v=\"1500\"/>"
           "<connRefOutput v=\"1501\"/></connection></connections><GUILayout><gpos v=\"276 100 0\"/></GUILayout>"
           "<compImplementation><compOutputBridge><output v=\"1101\"/></compOutputBridge></compImplementation></compNode>\n"
           "</compNodes><baseParameters/><root><rootOutputs><rootOutput><output v=\"1100\"/><format v=\"0\"/><usertag v=\"\"/>"
           "</rootOutput><rootOutput><output v=\"1101\"/><format v=\"0\"/><usertag v=\"\"/></rootOutput></rootOutputs></root>"
           "</graph></content></package>\n";
}

} // namespace designer_fixtures
