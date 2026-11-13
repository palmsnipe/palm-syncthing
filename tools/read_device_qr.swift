import Foundation
import Vision

guard CommandLine.arguments.count == 2 else {
    fputs("Usage: swift read_device_qr.swift SCREENSHOT\n", stderr)
    exit(2)
}
let request = VNDetectBarcodesRequest()
request.symbologies = [.qr]
let screenshot = URL(fileURLWithPath: CommandLine.arguments[1])
try VNImageRequestHandler(url: screenshot).perform([request])
guard let results = request.results, results.count == 1,
      let deviceID = results.first?.payloadStringValue else {
    fputs("Expected one readable Device ID QR code on the Palm screen\n", stderr)
    exit(1)
}
print(deviceID)
