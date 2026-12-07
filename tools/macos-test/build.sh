#!/bin/sh
# Builds BLETest.app next to this script. CoreBluetooth only runs inside an app bundle with a Bluetooth
# usage string, so run it through open, which also makes macOS ask once for Bluetooth access:
#   open -W -n --stdout out.txt --stderr out.txt BLETest.app [--args --fail-check]
set -e
cd "$(dirname "$0")"
mkdir -p BLETest.app/Contents/MacOS
cp Info.plist BLETest.app/Contents/Info.plist
swiftc -O -o BLETest.app/Contents/MacOS/BLETest main.swift
codesign -s - --force BLETest.app
