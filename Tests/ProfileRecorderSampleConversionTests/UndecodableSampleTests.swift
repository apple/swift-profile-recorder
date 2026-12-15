//===----------------------------------------------------------------------===//
//
// This source file is part of the Swift Profile Recorder open source project
//
// Copyright (c) 2026 Apple Inc. and the Swift Profile Recorder project authors
// Licensed under Apache License v2.0
//
// See LICENSE.txt for license information
// See CONTRIBUTORS.txt for the list of Swift Profile Recorder project authors
//
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//

import Logging
import NIO
import XCTest
import _NIOFileSystem

@testable import _ProfileRecorderSampleConversion

final class UndecodableSampleTests: XCTestCase {
    // A SMPL record that can't be decoded must drop that sample as a whole: the STCK frames that follow it belong to
    // it, not to the sample before it. Likewise, STCK lines after a DONE and before the next SMPL belong to no sample.
    func testSampleWithUndecodableHeaderIsDroppedWithItsStack() async throws {
        let raw = """
            [SWIPR] VERS { "version": 1}
            [SWIPR] VMAP {"path": "/lib/libfoo.so", "architecture": "arm64", "segmentSlide": "0x1000", \
            "segmentStartAddress": "0x2000", "segmentEndAddress": "0x3000"}
            [SWIPR] CONF { "sampleCount": 3, "microSecondsBetweenSamples": 10000, "currentTimeSeconds": 1, \
            "currentTimeNanoseconds": 0, }
            [SWIPR] SMPL {"pid": 1, "tid": 10, "name": "first", "timeSec": 1, "timeNSec": 100, "state": "running"}
            [SWIPR] STCK {"ip": "0x2100", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2345", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2456", "sp": "0x2"}
            [SWIPR] DONE
            [SWIPR] SMPL {"pid": 1, "tid": 11, "name": "my "worker"", "timeSec": 1, "timeNSec": 200, "state": "running"}
            [SWIPR] STCK {"ip": "0x2100", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2600", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2700", "sp": "0x2"}
            [SWIPR] DONE
            [SWIPR] SMPL {"pid": 1, "tid": 12, "name": "third", "timeSec": 1, "timeNSec": 300, "state": "running"}
            [SWIPR] STCK {"ip": "0x2100", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2800", "sp": "0x1"}
            [SWIPR] DONE
            [SWIPR] STCK {"ip": "0x2100", "sp": "0x1"}
            [SWIPR] STCK {"ip": "0x2900", "sp": "0x1"}
            [SWIPR] DONE

            """
        var logger = Logger(label: "\(Self.self)")
        logger.logLevel = .critical
        let output = try await FileSystem.shared.withTemporaryDirectory { _, directory in
            let rawPath = directory.appending("samples.raw")
            let collapsedPath = directory.appending("samples.collapsed")
            try await raw.write(toFileAt: rawPath)

            let converter = ProfileRecorderSampleConverter(
                config: .default,
                renderer: FlamegraphCollapsedOutputRenderer(),
                symbolizer: FakeSymbolizer()
            )
            try await converter.convert(
                inputRawProfileRecorderFormatPath: rawPath.string,
                outputPath: collapsedPath.string,
                format: .flamegraphCollapsedSymbolized,
                logger: logger
            )
            return String(
                buffer: try await ByteBuffer(contentsOf: collapsedPath, maximumSizeAllowed: .mebibytes(1))
            )
        }

        // The first frame of every stack is the signal handler's and gets dropped, and the converter moves every
        // instruction pointer back to the call instruction.
        #if arch(arm) || arch(arm64)
        let fixup = 4
        #else
        let fixup = 1
        #endif
        func frame(_ instructionPointer: Int) -> String {
            "fake<\(String(instructionPointer - fixup - 0x1000, radix: 16))>"
        }
        let expected = """
            \(frame(0x2456));\(frame(0x2345)) 1000000100
            \(frame(0x2800)) 1000000300

            """
        XCTAssertEqual(output, expected)
    }
}
