//===----------------------------------------------------------------------===//
//
// This source file is part of the Swift Profile Recorder open source project
//
// Copyright (c) 2024-2026 Apple Inc. and the Swift Profile Recorder project authors
// Licensed under Apache License v2.0
//
// See LICENSE.txt for license information
// See CONTRIBUTORS.txt for the list of Swift Profile Recorder project authors
//
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//
// This file has been adjusted for ProfileRecorder, originally of the Swift.org open source project
// swift-format-ignore-file

//===--- MemoryReader.swift -----------------------------------*- swift -*-===//
//
// This source file is part of the Swift.org open source project
//
// Copyright (c) 2023 Apple Inc. and the Swift project authors
// Licensed under Apache License v2.0 with Runtime Library Exception
//
// See https://swift.org/LICENSE.txt for license information
// See https://swift.org/CONTRIBUTORS.txt for the list of Swift project authors
//
//===----------------------------------------------------------------------===//
//
//  Provides the ability to read memory, both in the current process and
//  remotely.
//
//===----------------------------------------------------------------------===//



#if canImport(Darwin)
import Darwin
#elseif os(Windows)
import ucrt
import WinSDK
#elseif canImport(Glibc)
import Glibc
#elseif canImport(Musl)
import Musl
#elseif canImport(Android)
import Android
#endif

#if os(macOS)

#endif

#if os(Linux)

#endif


protocol MemoryReader {
  typealias Address = UInt64
  typealias Size = UInt64

  /// Preflight a fetch of the specified size at the specified location.
  /// This allows us to trap over-length reads before allocating memory.
  func prefetch(from address: Address, byteCount: Int) throws

  /// Fill the specified buffer with data from the specified location in
  /// the source.
  func fetch(from address: Address,
             into buffer: UnsafeMutableRawBufferPointer) throws

  /// Fill the specified buffer with data from the specified location in
  /// the source.
  func fetch<T>(from address: Address,
                into buffer: UnsafeMutableBufferPointer<T>) throws

  /// Write data from the specified location in the source through a pointer
  func fetch<T>(from addr: Address,
                into pointer: UnsafeMutablePointer<T>) throws

  /// Fetch an array of Ts from the specified location in the source
  func fetch<T>(from addr: Address, count: Int, as: T.Type) throws -> [T]

  /// Fetch a T from the specified location in the source
  func fetch<T>(from addr: Address, as: T.Type) throws -> T

  /// Fetch a NUL terminated string from the specified location in the source
  func fetchString(from addr: Address) throws -> (String?, consumedBytes: Int)

  /// Fetch a fixed-length string from the specified location in the source
  func fetchString(from addr: Address, length: Int) throws -> String?
}

enum MemoryReaderError: Error {
  case addressCalculationOverflow
}


extension MemoryReader {

  func prefetch(from address: Address, byteCount: Int) throws {
    guard let byteCountAsAddr = Address(exactly: byteCount) else {
      throw MemoryReaderError.addressCalculationOverflow
    }
    let (_, overflow) = address.addingReportingOverflow(byteCountAsAddr)
    if overflow {
      throw MemoryReaderError.addressCalculationOverflow
    }
  }

  func fetch<T>(from address: Address,
                       into buffer: UnsafeMutableBufferPointer<T>) throws {
    try fetch(from: address, into: UnsafeMutableRawBufferPointer(buffer))
  }

  func fetch<T>(from addr: Address,
                       into pointer: UnsafeMutablePointer<T>) throws {
    try fetch(from: addr,
              into: UnsafeMutableBufferPointer(start: pointer, count: 1))
  }

  func fetch<T>(from addr: Address, count: Int, as: T.Type) throws -> [T] {
    let (byteCount, overflow)
      = count.multipliedReportingOverflow(by: MemoryLayout<T>.stride)
    if overflow {
      throw MemoryReaderError.addressCalculationOverflow
    }

    try prefetch(from: addr, byteCount: byteCount)

    let array = try Array<T>(unsafeUninitializedCapacity: count){
      buffer, initializedCount in

      try fetch(from: addr, into: buffer)

      initializedCount = count
    }

    return array
  }

  func fetch<T>(from addr: Address, as: T.Type) throws -> T {
    return try withUnsafeTemporaryAllocation(of: T.self, capacity: 1) { buf in
      try fetch(from: addr, into: buf)
      return buf[0]
    }
  }

  func fetchString(from addr: Address) throws -> (String?, consumedBytes: Int) {
    var bytes: [UInt8] = []
    var ptr = addr
    while true {
      let ch = try fetch(from: ptr, as: UInt8.self)
      if ch == 0 {
        break
      }
      bytes.append(ch)
      ptr += 1
    }

    return (String(decoding: bytes, as: UTF8.self), consumedBytes: bytes.count)
  }

  func fetchString(from addr: Address, length: Int) throws -> String? {
    let bytes = try fetch(from: addr, count: length, as: UInt8.self)
    return String(decoding: bytes, as: UTF8.self)
  }
}


struct UnsafeLocalMemoryReader: MemoryReader {
  init() {}

  func fetch(from address: Address,
                    into buffer: UnsafeMutableRawBufferPointer) throws {
    buffer.baseAddress!.copyMemory(
      from: UnsafeRawPointer(bitPattern: UInt(address))!,
      byteCount: buffer.count
    )
  }

  func fetch<T>(from address: Address, as type: T.Type) throws -> T {
    let ptr = UnsafeRawPointer(bitPattern: UInt(address))!
    return ptr.loadUnaligned(fromByteOffset: 0, as: type)
  }

  func fetchString(from address: Address) throws -> (String?, consumedBytes: Int) {
    let ptr = UnsafeRawPointer(bitPattern: UInt(address))!
    guard let str = String(validatingUTF8: ptr.assumingMemoryBound(to: CChar.self)) else {
      return (nil, 0)
    }
    return (str, consumedBytes: str.utf8.count)
  }
}

