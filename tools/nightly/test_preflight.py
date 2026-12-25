#!/usr/bin/env python3
"""Offline tests for the scheduled nightly preflight. Run with python3 -m unittest discover -s tools/nightly."""

import json
import os
import pathlib
import subprocess
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
WORKFLOW = HERE.parent.parent / ".github/workflows/nightly.yml"
SHA = "a" * 40
OLD = "b" * 40
PLATFORMS = ("linux-x86_64", "macos-arm64", "macos-x86_64", "windows-x86_64")

GH = """#!/bin/sh
printf '%s\\n' "$*" >> "$MOCK_LOG"
case "$1" in
  api)
    [ "${MOCK_SHA:-}" != "missing" ] || exit 1
    printf '%s\\n' "${MOCK_SHA:-}"
    exit "${MOCK_EXIT:-0}"
    ;;
  release)
    [ -f "$MOCK_MANIFEST" ] || exit 1
    cp "$MOCK_MANIFEST" "$7"
    ;;
  *) exit 2 ;;
esac
"""

class PreflightTests(unittest.TestCase):
    def probe(self, *, event="schedule", force="", candidate=SHA, status=0,
              assets=None, malformed=False, platforms=PLATFORMS):
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            gh = root / "gh"
            gh.write_text(GH)
            gh.chmod(0o755)
            manifest = root / "manifest.json"
            if assets is not None:
                manifest.write_text(json.dumps({"assets": assets}) if not malformed else "{")
            log = root / "calls"
            env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}",
                       NIGHTLY_EVENT=event, FORCE=force, NIGHTLY_REF="main",
                       GH_REPO="example/kicad", MOCK_LOG=str(log),
                       MOCK_SHA=candidate, MOCK_EXIT=str(status), MOCK_MANIFEST=str(manifest))
            result = subprocess.run(["bash", HERE / "preflight.sh", *platforms],
                                    env=env, check=True, capture_output=True, text=True)
            outputs = dict(line.split("=", 1) for line in result.stdout.splitlines())
            return outputs, log.read_text().splitlines() if log.exists() else []

    def test_exact_current_all_platforms(self):
        outputs, calls = self.probe(assets={p: {"commit": SHA} for p in PLATFORMS})
        self.assertEqual(outputs, {"sha": SHA, "skip": "true"})
        self.assertEqual(len(calls), 2)
        self.assertIn("git/ref/heads/main", calls[0])
        self.assertIn("release download nightly", calls[1])

    def test_missing_or_stale_platform_requires_checkout_of_resolved_sha(self):
        for assets in ({p: {"commit": SHA} for p in PLATFORMS[:-1]},
                       {p: {"commit": OLD if p == "windows-x86_64" else SHA} for p in PLATFORMS}):
            outputs, _ = self.probe(assets=assets)
            self.assertEqual(outputs, {"sha": SHA, "skip": "false"})

    def test_missing_or_bad_manifest_requires_checkout(self):
        for kwargs in ({}, {"assets": {}, "malformed": True},
                       {"assets": {"linux-x86_64": "broken"}}):
            outputs, _ = self.probe(**kwargs)
            self.assertEqual(outputs, {"sha": SHA, "skip": "false"})

    def test_uncertain_ref_resolution_falls_back_to_original_checkout(self):
        for candidate, status in (("missing", 0), ("not-a-sha", 0), (SHA, 1), ("", 0)):
            with self.subTest(candidate=candidate, status=status):
                outputs, calls = self.probe(candidate=candidate, status=status)
                self.assertEqual(outputs, {"sha": "", "skip": "false"})
                self.assertEqual(len(calls), 1)

    def test_manual_tag_push_force_and_empty_matrix_never_preflight(self):
        for kwargs in ({"event": "workflow_dispatch"}, {"event": "push"},
                       {"force": "true"}, {"platforms": ()}):
            outputs, calls = self.probe(**kwargs)
            self.assertEqual(outputs, {"sha": "", "skip": "false"})
            self.assertEqual(calls, [])

    def test_selected_platform_uses_same_manifest_semantics(self):
        outputs, _ = self.probe(assets={"linux-x86_64": {"commit": SHA}},
                                platforms=("linux-x86_64",))
        self.assertEqual(outputs, {"sha": SHA, "skip": "true"})

    def test_workflow_resolved_ref_is_pinned_and_release_still_needs_build(self):
        text = WORKFLOW.read_text()
        prepare, tail = text.split("  # ------------------------------------------------------------------ build per platform", 1)
        self.assertIn("ref: ${{ steps.preflight.outputs.sha || inputs.ref || env.NIGHTLY_REF }}", prepare)
        self.assertEqual(prepare.count("if: steps.preflight.outputs.skip != 'true'"), 2)
        self.assertIn("SHA: ${{ steps.info.outputs.sha || steps.preflight.outputs.sha }}", prepare)
        self.assertIn("if: needs.prepare.outputs.skip != 'true'", tail)
        self.assertIn("needs.build.result != 'skipped'", tail)
        self.assertIn("ref: ${{ needs.prepare.outputs.sha }}", tail)

if __name__ == "__main__":
    unittest.main()
