// Ed25519, for the update feed (ADR-3417): Apple's CryptoKit, so that Sparkle's signatures are checked by other code than made them.
//
//   swift ed25519.swift new <file>                            writes a new private key (as Sparkle keeps it), prints its public half
//   swift ed25519.swift check <public-key> <file> <signature>
//   swift ed25519.swift check-feed <public-key> <appcast.xml>   the signature is in the feed's last lines
//
// Keys and signatures are base64. "new" is for tests. The key that signs real updates is made by hand (docs/development/ci.md).
import CryptoKit
import Foundation

func fail(_ why: String) -> Never {
    FileHandle.standardError.write(Data("ed25519: FAIL: \(why)\n".utf8))
    exit(1)
}

func check(_ key: String, _ data: Data, _ signature: String, _ name: String) {
    guard let raw = Data(base64Encoded: key), let publicKey = try? Curve25519.Signing.PublicKey(rawRepresentation: raw) else { fail("not a public key") }
    guard let bytes = Data(base64Encoded: signature), publicKey.isValidSignature(bytes, for: data) else { fail("\(name) is not signed with this key") }
}

let args = CommandLine.arguments
switch args.count > 1 ? args[1] : "" {
case "new" where args.count == 3:
    let key = Curve25519.Signing.PrivateKey()
    guard FileManager.default.createFile(atPath: args[2], contents: Data((key.rawRepresentation.base64EncodedString() + "\n").utf8), attributes: [.posixPermissions: 0o600])
    else { fail("cannot write \(args[2])") }
    print(key.publicKey.rawRepresentation.base64EncodedString())
case "check" where args.count == 5:
    guard let data = FileManager.default.contents(atPath: args[3]) else { fail("cannot read \(args[3])") }
    check(args[2], data, args[4], args[3])
case "check-feed" where args.count == 4:
    guard let data = FileManager.default.contents(atPath: args[3]) else { fail("cannot read \(args[3])") }
    // As Sparkle does (SPUExtractSignedFeed.m): what comes before the last such block is what was signed.
    guard let block = data.range(of: Data("<!-- sparkle-signatures:\n".utf8), options: .backwards),
          let lines = String(data: data[block.upperBound...], encoding: .utf8)?.split(separator: "\n"),
          let line = lines.first(where: { $0.hasPrefix("edSignature:") }) else { fail("the feed is not signed") }
    check(args[2], data[..<block.lowerBound], line.dropFirst("edSignature:".count).trimmingCharacters(in: .whitespaces), args[3])
default:
    fail("usage: see the top of ed25519.swift")
}
