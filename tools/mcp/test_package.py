"""
Tests for the dmq-mcp package: the version is the same in dmq_mcp.py and
server.json, PyPI.md carries the registry's ownership line, and the server
starts over stdio and lists its tools. The last test needs the mcp package
and is skipped without it.

Usage:
    python tools/mcp/test_package.py
    DMQ_MCP_COMMAND=dmq-mcp python tools/mcp/test_package.py   # test the installed command
"""

import asyncio
import json
import os
import re
import shlex
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


def source_version() -> str:
    # Read, not imported: importing dmq_mcp needs the mcp package
    text = (HERE / "dmq_mcp.py").read_text(encoding="utf-8")
    return re.search(r'^__version__ = "([^"]+)"', text, re.MULTILINE).group(1)


class PackageMetadata(unittest.TestCase):
    def setUp(self):
        self.server = json.loads((HERE / "server.json").read_text(encoding="utf-8"))

    def test_versions_match(self):
        version = source_version()
        self.assertRegex(version, r"^\d+\.\d+\.\d+$")
        self.assertEqual(self.server["version"], version, "server.json version")
        for pkg in self.server["packages"]:
            self.assertEqual(pkg["version"], version, f"server.json {pkg['identifier']} version")

    def test_registry_ownership_line(self):
        # The MCP Registry accepts the PyPI package only if its README names the server
        readme = (HERE / "PYPI.md").read_text(encoding="utf-8")
        self.assertIn(f"mcp-name: {self.server['name']} ", readme)

    def test_registry_limits(self):
        self.assertLessEqual(len(self.server["description"]), 100)
        self.assertEqual([p["identifier"] for p in self.server["packages"]], ["dmq-mcp"])


TOOLS_READ_ONLY = {"get_status", "diagnose", "list_nodes", "list_topics", "read_topic",
                   "sample_traffic", "thread_table", "recent_logs"}


class ServerStarts(unittest.TestCase):
    def test_lists_read_only_tools(self):
        try:
            from mcp import ClientSession, StdioServerParameters
            from mcp.client.stdio import stdio_client
        except ModuleNotFoundError:   # not installed; an mcp that fails to import is an error
            self.skipTest("mcp is not installed")

        # Unused ports, so a console or another server on 9999/9998 doesn't matter
        command = shlex.split(os.environ.get("DMQ_MCP_COMMAND", "")) or [sys.executable, str(HERE / "dmq_mcp.py")]
        params = StdioServerParameters(command=command[0],
                                       args=command[1:] + ["--spy-port", "19999", "--node-port", "19998",
                                                           "--bind", "127.0.0.1"])

        async def run():
            async with stdio_client(params) as (read, write):
                async with ClientSession(read, write) as session:
                    await session.initialize()
                    tools = (await session.list_tools()).tools
                    status = await session.call_tool("get_status", {})
                    return tools, status

        tools, status = asyncio.run(asyncio.wait_for(run(), timeout=60))
        names = {t.name for t in tools}
        self.assertEqual(names, TOOLS_READ_ONLY, "without --mqtt-broker only the read-only tools exist")
        for tool in tools:
            self.assertTrue(field(tool.annotations, "read_only_hint", "readOnlyHint"), tool.name)
        self.assertFalse(field(status, "is_error", "isError"))


def field(obj, name: str, name_1x: str):
    """An attribute under its mcp 2.x name or its 1.x (camelCase) name."""
    return getattr(obj, name, None) if hasattr(obj, name) else getattr(obj, name_1x, None)


if __name__ == "__main__":
    unittest.main()
