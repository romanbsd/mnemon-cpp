#!/usr/bin/env python3
"""Embed the built web workspace (web/dist, vendored from upstream) byte for byte."""
import pathlib
import sys

sys.dont_write_bytecode = True
from gen_embedded_assets import cxx_array


def main() -> None:
    root, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    files = sorted(p for p in root.rglob("*") if p.is_file() and p.name != ".DS_Store")
    arrays = [cxx_array(f"k{i}", p.read_bytes()) for i, p in enumerate(files)]
    cases = [
        f'  if (path == "{p.relative_to(root).as_posix()}") '
        f"return std::string_view(reinterpret_cast<const char*>(k{i}), sizeof k{i});"
        for i, p in enumerate(files)
    ]
    out.write_text(
        "\n".join(
            [
                '#include "web_assets.hpp"',
                "",
                *arrays,
                "",
                "std::optional<std::string_view> mnemon::embedded::web_asset(std::string_view path) {",
                *cases,
                "  return std::nullopt;",
                "}",
                "",
            ]
        )
    )


main()
