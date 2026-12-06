#!/usr/bin/env python3
"""Starter template for a cmus Protocol v1 streaming provider.

Copy this file to ~/.config/cmus/providers/<yourname>, chmod +x it,
and validate with: scripts/check_provider.sh ~/.config/cmus/providers/<yourname>
"""

import sys


def emit(*cols) -> None:
    print("\t".join(str(c).replace("\t", " ").replace("\r", " ").replace("\n", " ") for c in cols))


def main() -> None:
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""

    if cmd == "info":
        emit("protocol", 1)
        emit("name", "example")
        emit("title", "Example Source")
        emit("capabilities", "browse,search")
        # Add match lines only if capabilities includes "resolve":
        # emit("match", "https://example.com/watch/")
        return

    if cmd == "browse":
        node_id = sys.argv[2] if len(sys.argv) > 2 else ""
        if not node_id:
            emit("dir", "featured", "Featured", "1 track")
        elif node_id == "featured":
            emit("track", "https://example.com/sample.mp3", "Sample Track", "Artist", "Album", 180, "file")
        else:
            sys.exit(f"unknown node: {node_id}")
        return

    if cmd == "search":
        query = sys.argv[2] if len(sys.argv) > 2 else ""
        if query:
            emit("track", "https://example.com/sample.mp3", f"Match: {query}", "Artist", "Album", 180, "file")
        return

    sys.exit(f"unsupported command: {cmd}")


if __name__ == "__main__":
    main()
