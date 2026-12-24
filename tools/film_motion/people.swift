// Person boxes and 3D body joints from a folder of frames, with Apple's Vision. No GPU.
import Foundation; import Vision; import CoreML; import AppKit
let dir = CommandLine.arguments[1], out = CommandLine.arguments[2]
let files = try! FileManager.default.contentsOfDirectory(atPath: dir).filter{$0.hasSuffix(".png")}.sorted()
func noGPU(_ r: VNRequest) { if let s = try? r.supportedComputeStageDevices { for (k,d) in s { let c = d.filter{ if case .gpu = $0 { return false }; return true }; if let x = c.last { r.setComputeDevice(x, for: k) } } } }
var all: [[String: Any]] = []; let t0 = Date(); var dev = Set<String>()
for f in files { autoreleasepool {
  let h = VNImageRequestHandler(url: URL(fileURLWithPath: dir + "/" + f)); let a = VNDetectHumanRectanglesRequest(); a.upperBodyOnly = false; let b = VNDetectHumanBodyPose3DRequest(); let c = VNDetectHumanBodyPoseRequest()
  for r in [a,b,c] as [VNRequest] { noGPU(r) }
  if dev.isEmpty, let s = try? b.supportedComputeStageDevices { for (k,d) in s { dev.insert("\(k.rawValue): \(d)") } }
  var row: [String: Any] = ["frame": f]
  do { try h.perform([a,b,c]) } catch { row["error"] = "\(error)" }
  if let o = a.results?.max(by: {$0.boundingBox.height < $1.boundingBox.height}) { let q = o.boundingBox; row["box"] = [q.minX,q.minY,q.width,q.height]; row["confidence"] = o.confidence }
  if let o = b.results?.first { var j: [String: [Float]] = [:]; for n in o.availableJointNames { if let p = try? o.recognizedPoint(n) { let m = p.position; j[n.rawValue.rawValue] = [m.columns.3.x,m.columns.3.y,m.columns.3.z] } }
    let m = o.cameraOriginMatrix; row["joints"] = j; row["height"] = o.bodyHeight; row["measured"] = o.heightEstimation == .measured; row["camera"] = [m.columns.0,m.columns.1,m.columns.2,m.columns.3].map{[$0.x,$0.y,$0.z,$0.w]} }
  if let o = c.results?.first, let p = try? o.recognizedPoints(.all) { row["joints2d"] = Dictionary(uniqueKeysWithValues: p.map{($0.key.rawValue.rawValue,[Double($0.value.location.x),Double($0.value.location.y),Double($0.value.confidence)])}) }
  all.append(row) } }
print("frames", files.count, "seconds", Date().timeIntervalSince(t0)); print(dev)
try! JSONSerialization.data(withJSONObject: all).write(to: URL(fileURLWithPath: out))
