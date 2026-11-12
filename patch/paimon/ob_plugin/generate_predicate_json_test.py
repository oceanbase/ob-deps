#!/usr/bin/env python3
"""Build a test translation unit from the production predicate parser."""

import pathlib
import sys


def main() -> None:
    if len(sys.argv) != 4:
        raise SystemExit("usage: generate_predicate_json_test.py PLUGIN_CPP TEST_BODY OUTPUT")
    plugin_path, body_path, output_path = map(pathlib.Path, sys.argv[1:])
    source = plugin_path.read_text()
    marker = "struct PlanPinState {"
    if source.count(marker) != 1:
        raise SystemExit("production parser boundary changed; update this test generator")
    parser_prefix = source.split(marker, 1)[0]
    body = body_path.read_text()
    output_path.write_text(parser_prefix + "\n} // namespace\n\n" + body)


if __name__ == "__main__":
    main()
