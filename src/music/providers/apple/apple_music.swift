// avgen_apple_music: asks Apple's MusicUnderstanding framework (macOS 27 and later) about one audio file and prints
// the answer as JSON on standard output. AV Gen runs it as a child process (src/music/providers/apple_music.cpp), so the
// framework's memory, and any hang, stay out of the app.
//
//   avgen_apple_music AUDIO
//
// Output (version 1): sections, key ranges, beats, bars, tempo, and an "unavailable" list naming each part the framework
// did not give. Exit 0 with the JSON, or non-zero with one line on standard error. The audio stays on this machine.

import AVFoundation
import Foundation
import MusicUnderstanding

func seconds(_ t: CMTime) -> Double { t.isNumeric ? t.seconds : 0 }
func span(_ r: CMTimeRange) -> [String: Any] { ["start": seconds(r.start), "end": seconds(r.end)] }

let tonics: [KeyResult.Tonic: String] = [
    .a: "A", .aSharp: "A#", .bFlat: "A#", .b: "B", .c: "C", .cSharp: "C#", .dFlat: "C#", .d: "D", .dSharp: "D#",
    .eFlat: "D#", .e: "E", .f: "F", .fSharp: "F#", .gFlat: "F#", .g: "G", .gSharp: "G#", .aFlat: "G#",
]

// JSON has no NaN or infinity: a value the framework could not give is null.
func clean(_ v: Any) -> Any {
    if let d = v as? Double { return d.isFinite ? d : NSNull() }
    if let a = v as? [Any] { return a.map(clean) }
    if let m = v as? [String: Any] { return m.mapValues(clean) }
    return v
}

@main struct Main {
    static func main() async {
        let args = CommandLine.arguments
        guard args.count == 2 else {
            FileHandle.standardError.write(Data("usage: avgen_apple_music AUDIO\n".utf8))
            exit(2)
        }
        do {
            let clock = ContinuousClock()
            let begin = clock.now
            let asset = AVURLAsset(url: URL(fileURLWithPath: args[1]),
                                   options: [AVURLAssetPreferPreciseDurationAndTimingKey: true])
            let session = try await MusicUnderstandingSession(asset: asset)
            let result = try await session.analyze()
            let took = begin.duration(to: clock.now)
            let elapsed = Double(took.components.seconds) + Double(took.components.attoseconds) * 1e-18
            var usage = rusage()
            getrusage(RUSAGE_SELF, &usage)
            let os = ProcessInfo.processInfo.operatingSystemVersion

            var out: [String: Any] = [
                "format": "avgen-apple-music", "version": 1,
                "os": "\(os.majorVersion).\(os.minorVersion).\(os.patchVersion)",
                "seconds": elapsed, "peakMemoryMb": Double(usage.ru_maxrss) / 1_048_576,
                "durationSeconds": seconds(try await asset.load(.duration)),
            ]
            var missing: [[String: String]] = []
            if let r = result.rhythm {
                out["beats"] = r.beats.map(seconds)
                out["bars"] = r.bars.map(seconds)
                if let bpm = r.beatsPerMinute { out["bpm"] = Double(bpm) } else {
                    missing.append(["what": "bpm", "reason": "the framework gave none"])
                }
            } else { missing.append(["what": "beats", "reason": "the framework gave no rhythm result"]) }
            if let s = result.structure {
                out["sections"] = s.sections.map(span)
            } else { missing.append(["what": "sections", "reason": "the framework gave no structure result"]) }
            if let k = result.key {
                out["keys"] = k.ranges.map { r -> [String: Any] in
                    var d = span(r.range)
                    d["tonic"] = tonics[r.value.tonic] ?? r.value.tonic.rawValue
                    d["mode"] = r.value.mode.rawValue
                    return d
                }
            } else { missing.append(["what": "keys", "reason": "the framework gave no key result"]) }
            out["unavailable"] = missing
            FileHandle.standardOutput.write(try JSONSerialization.data(withJSONObject: clean(out), options: [.sortedKeys]))
        } catch {
            FileHandle.standardError.write(Data("avgen_apple_music: \(error)\n".utf8))
            exit(1)
        }
    }
}
