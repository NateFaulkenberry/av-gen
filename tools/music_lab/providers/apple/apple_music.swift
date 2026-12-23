// A small standalone reader of Apple's MusicUnderstanding framework (macOS 27+), for the Music Lab's E2 trial. It is
// not part of AV Gen: nothing links it, and it writes one JSON file per run in the lab's estimate shape (FORMAT.md),
// with the framework's own answer kept whole under "raw".
//
//   swiftc -O -target arm64-apple-macos27.0 apple_music.swift -o apple_music
//   ./apple_music AUDIO ID INPUT > out.json        INPUT: "mix" or "stem:<key>"
//
// One file per process, so the time and peak memory are that file's own. The audio stays on this machine.

import AVFoundation
import Foundation
import MusicUnderstanding

func seconds(_ t: CMTime) -> Double { t.isNumeric ? t.seconds : 0 }
func span(_ r: CMTimeRange) -> [String: Any] { ["start": seconds(r.start), "end": seconds(r.end)] }

let tonics: [KeyResult.Tonic: String] = [
    .a: "A", .aSharp: "A#", .bFlat: "A#", .b: "B", .c: "C", .cSharp: "C#", .dFlat: "C#", .d: "D", .dSharp: "D#",
    .eFlat: "D#", .e: "E", .f: "F", .fSharp: "F#", .gFlat: "F#", .g: "G", .gSharp: "G#", .aFlat: "G#",
]

@main struct Main {
    static func main() async {
        let args = CommandLine.arguments
        guard args.count == 4 else {
            FileHandle.standardError.write(Data("usage: apple_music AUDIO ID mix|stem:<key>\n".utf8))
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

            var out: [String: Any] = [
                "format": "avgen-music-lab-estimate", "version": 1, "id": args[2], "method": "apple", "input": args[3],
                "methodVersion": ProcessInfo.processInfo.operatingSystemVersionString,
                "cost": ["seconds": elapsed, "peakMemoryMb": Double(usage.ru_maxrss) / 1_048_576, "cached": false],
                "durationSeconds": seconds(try await asset.load(.duration)),
            ]
            var missing: [[String: String]] = []
            if let r = result.rhythm {
                out["beats"] = r.beats.map(seconds)
                out["downbeats"] = r.bars.map(seconds)
                if let bpm = r.beatsPerMinute { out["bpm"] = Double(bpm) } else {
                    missing.append(["what": "bpm", "reason": "the framework gave none"])
                }
            } else { missing.append(["what": "beats", "reason": "the framework gave no rhythm result"]) }
            if let s = result.structure {
                out["sections"] = s.sections.map(span)
                out["segments"] = s.segments.map(span)
                out["phrases"] = s.phrases.map(span)
            } else { missing.append(["what": "sections", "reason": "the framework gave no structure result"]) }
            if let k = result.key {
                out["keys"] = k.ranges.map { r -> [String: Any] in
                    var d = span(r.range)
                    d["tonic"] = tonics[r.value.tonic] ?? r.value.tonic.rawValue
                    d["mode"] = r.value.mode.rawValue
                    return d
                }
            } else { missing.append(["what": "keys", "reason": "the framework gave no key result"]) }
            if let l = result.loudness {
                out["loudness"] = ["integrated": Double(l.integrated.value), "peak": Double(l.peak.value),
                                   "peakAt": seconds(l.peak.time),
                                   "shortTerm": l.shortTerm.map { [seconds($0.time), Double($0.value)] },
                                   "momentaryCount": l.momentary.count] as [String: Any]
            } else { missing.append(["what": "loudness", "reason": "the framework gave no loudness result"]) }
            if let p = result.pace {
                out["pace"] = p.ranges.map { r -> [String: Any] in
                    var d = span(r.range); d["value"] = r.value; return d
                }
            }
            if let a = result.instrumentActivity {
                var ranges: [String: Any] = [:], curves: [String: Any] = [:]
                for (k, v) in a.ranges { ranges[k.rawValue] = v.map { [seconds($0.start), seconds($0.end)] } }
                for (k, v) in a.activity { curves[k.rawValue] = v.map { [seconds($0.time), Double($0.value)] } }
                out["instrumentRanges"] = ranges
                out["instrumentCurves"] = curves
            } else { missing.append(["what": "instruments", "reason": "the framework gave no activity result"]) }
            out["unavailable"] = missing
            // JSON has no NaN or infinity: silence has no loudness.
            func clean(_ v: Any) -> Any {
                if let d = v as? Double { return d.isFinite ? d : NSNull() }
                if let a = v as? [Any] { return a.map(clean) }
                if let m = v as? [String: Any] { return m.mapValues(clean) }
                return v
            }
            FileHandle.standardOutput.write(try JSONSerialization.data(withJSONObject: clean(out), options: [.sortedKeys]))
        } catch {
            FileHandle.standardError.write(Data("apple_music: \(error)\n".utf8))
            exit(1)
        }
    }
}
