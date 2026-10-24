#!/usr/bin/env python3
"""Validate RDMA configuration with synthetic dependencies, without hardware."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class RpcTransportCmakeTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="drex-rdma-configure-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.prefix = self.root / "prefix"
        for relative in ("include/brpc/rdma", "lib/pkgconfig"):
            (self.prefix / relative).mkdir(parents=True)
        (self.root / "gflags include/gflags").mkdir(parents=True)
        (self.root / "verbs include").mkdir()
        (self.prefix / "lib/libbrpc.a").write_bytes(b"!<arch>\n")
        (self.prefix / "lib/pkgconfig/brpc.pc").write_text("Version: 1.18.0\n")
        (self.root / "gflags include/gflags/gflags.h").write_text(
            "#define DREX_FIXTURE_GFLAGS 1\n")
        (self.prefix / "include/brpc/channel.h").write_text(
            '#pragma once\n#include <gflags/gflags.h>\n'
            '#ifndef DREX_FIXTURE_GFLAGS\n#error custom gflags include path missing\n#endif\n'
            'namespace brpc { enum SocketMode { SOCKET_MODE_RDMA };\n'
            'struct ChannelOptions { SocketMode socket_mode; }; }\n')
        (self.prefix / "include/brpc/server.h").write_text(
            '#pragma once\n#include "channel.h"\n'
            'namespace brpc { struct ServerOptions { SocketMode socket_mode; }; }\n')
        self.rdma_header = self.prefix / "include/brpc/rdma/rdma_helper.h"
        self.rdma_header.write_text(
            'namespace brpc::rdma { inline bool IsRdmaAvailable() { return true; } }\n')
        (self.root / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.22)\nproject(Fixture CXX)\n'
            'set(CMAKE_CXX_STANDARD 17)\n'
            'set(RPC_THIRD_PARTY_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/prefix")\n'
            'set(BRPC_LIB "${RPC_THIRD_PARTY_PREFIX}/lib/libbrpc.a")\n'
            'set(BRPC_INCLUDE_PATH "${RPC_THIRD_PARTY_PREFIX}/include")\n'
            'set(GFLAGS_INCLUDE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/gflags include")\n'
            'set(DREX_IBVERBS_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/verbs include")\n'
            'set(DREX_IBVERBS_LIBRARY "${BRPC_LIB}")\n'
            f'include("{(ROOT / "cmake/RpcTransport.cmake").as_posix()}")\n')

    def configure(self, *options):
        return subprocess.run(
            ["cmake", "-S", str(self.root), "-B", str(self.root / "build"), *options],
            capture_output=True, text=True, timeout=15)

    def test_probe_honors_nonstandard_gflags_include_directory(self):
        result = self.configure("-DDREX_ENABLE_RDMA=ON")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("optional RDMA", result.stdout)

    def test_old_dependency_metadata_is_rejected(self):
        (self.prefix / "lib/pkgconfig/brpc.pc").write_text("Version: 1.14.1\n")
        result = self.configure("-DDREX_ENABLE_RDMA=ON")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires bRPC 1.18.0 or newer", result.stderr)

    def test_missing_rdma_symbol_fails_and_reconfigure_can_recover(self):
        implementation = self.rdma_header.read_text()
        self.rdma_header.write_text('namespace brpc::rdma { bool IsRdmaAvailable(); }\n')
        result = self.configure("-DDREX_ENABLE_RDMA=ON")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("do not provide RDMA", result.stderr)
        self.rdma_header.write_text(implementation)
        result = self.configure("-DDREX_ENABLE_RDMA=ON")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_default_tcp_does_not_require_rdma_metadata(self):
        (self.prefix / "lib/pkgconfig/brpc.pc").unlink()
        result = self.configure()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("TCP only", result.stdout)


if __name__ == "__main__":
    unittest.main()
