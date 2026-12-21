"""Exercise the hygiene CLI against real disposable Git repositories."""

from pathlib import Path
import contextlib
import importlib.util
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest import mock
import struct
import zlib


SCRIPT = Path(__file__).resolve().parents[1] / "check-hygiene.py"
FORMATTER = shutil.which("clang-format") or str(
    Path(os.environ.get("ProgramFiles", "")) / "LLVM/bin/clang-format.exe"
)


class HygieneTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.repo = Path(self.temp.name)
        self.git("init", "--initial-branch=main")
        self.git("config", "user.name", "Hygiene Test")
        self.git("config", "user.email", "hygiene@example.invalid")
        self.git("config", "core.autocrlf", "false")
        self.write(".clang-format", "BasedOnStyle: LLVM\nIndentWidth: 4\n")
        self.write(".gitignore", "bin/\npackages/\n")
        self.write("README.md", "Baseline\n")
        self.commit()
        self.git("checkout", "-b", "topic")

    def git(self, *args, input=None):
        return subprocess.run(
            ["git", "-C", str(self.repo), *args], input=input,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True,
        ).stdout

    def write(self, name, text):
        path = self.repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode("utf-8"))

    def commit(self):
        self.git("add", "--all")
        self.git("commit", "-m", "test fixture")

    def check(self, *args):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--repo", str(self.repo),
             "--clang-format", FORMATTER, "--base", "main", *args], capture_output=True, text=True,
        )
        return result.returncode, result.stdout + result.stderr

    def assert_passes(self, *args):
        code, output = self.check(*args)
        self.assertEqual(code, 0, output)
        self.assertIn("PASS", output)

    def assert_rejects(self, reason, *args):
        code, output = self.check(*args)
        self.assertNotEqual(code, 0, output)
        self.assertIn(reason, output)

    def test_invalid_base_fails_instead_of_checking_nothing(self):
        self.assert_rejects("base", "--base", "missing-ref")

    def test_clean_tree_with_explicit_base(self):
        self.assert_passes()

    def check_default(self, baseline):
        # Substitute only the immutable upstream commit identity with this real fixture's commit.
        # Argument parsing, Git queries, working-tree reads, and hygiene checks execute unchanged.
        spec = importlib.util.spec_from_file_location("hygiene_cli", SCRIPT)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        output = io.StringIO()
        with mock.patch.object(module, "NR_BASELINE", baseline), mock.patch.object(
            sys, "argv", [str(SCRIPT), "--repo", str(self.repo), "--clang-format", FORMATTER]
        ), contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            code = module.main()
        return code, output.getvalue()

    def test_default_works_without_local_main(self):
        self.git("branch", "-m", "main", "stable")
        baseline = self.git("rev-parse", "stable").decode().strip()
        code, output = self.check_default(baseline)
        self.assertEqual(code, 0, output)
        self.assertIn("PASS:", output)
        self.assertIn(f"base {baseline}", output)

    def test_default_without_local_main_still_checks_working_tree(self):
        self.git("branch", "-m", "main", "stable")
        baseline = self.git("rev-parse", "stable").decode().strip()
        self.write("new.md", "bad trailing whitespace \n")
        code, output = self.check_default(baseline)
        self.assertNotEqual(code, 0, output)
        self.assertIn("whitespace: new.md:1", output)
        self.assertNotIn("PASS:", output)

    def test_default_missing_baseline_fails_closed_without_local_main(self):
        self.git("branch", "-m", "main", "stable")
        code, output = self.check_default("0" * 40)
        self.assertNotEqual(code, 0, output)
        self.assertIn("base must resolve", output)
        self.assertNotIn("PASS:", output)

    def test_untracked_text_is_checked(self):
        self.write("new.md", "bad trailing whitespace \n")
        self.assert_rejects("whitespace")

    def test_uncommitted_fix_supersedes_bad_committed_content(self):
        self.write("README.md", "Bad \n")
        self.commit()
        self.write("README.md", "Fixed\n")
        self.assert_passes()

    def test_crlf_checkout_is_not_a_whitespace_defect(self):
        self.write("README.md", "Baseline\r\nAdded\r\n")
        self.assert_passes()

    def test_deleted_file_is_not_read_or_formatted(self):
        self.write("old.cpp", "int  old;\n")
        self.commit()
        self.git("branch", "-f", "main", "HEAD")
        (self.repo / "old.cpp").unlink()
        self.assert_passes()

    def test_renamed_cpp_receives_full_file_format_check(self):
        self.write("old.cpp", "int  old;\n")
        self.commit()
        self.git("branch", "-f", "main", "HEAD")
        self.git("mv", "old.cpp", "new.cpp")
        self.assert_rejects("format: new.cpp")

    def test_new_source_checks_the_actual_full_text(self):
        self.write("new.cpp", "int  value;\n")
        self.assert_rejects("format: new.cpp")
        self.write("new.cpp", "int value;\n")
        self.assert_passes()

    def test_modified_cpp_limits_formatter_to_changed_lines(self):
        self.write("old.cpp", "int  inherited;\n\nint changed;\n")
        self.commit()
        self.git("branch", "-f", "main", "HEAD")
        self.write("old.cpp", "int  inherited;\n\nint clean;\n")
        self.assert_passes()
        self.write("old.cpp", "int  inherited;\n\nint  bad;\n")
        self.assert_rejects("format: old.cpp")

    def test_external_code_is_excluded_only_from_formatting(self):
        self.write("external/vendor.cpp", "int  inherited;\n")
        self.assert_passes()
        self.write("external/vendor.cpp", "int  inherited; \n")
        self.assert_rejects("whitespace")

    def vendor_manifest(self, content):
        self.write("nr-frame-generation/vendor/ofxr/source.cpp", content)
        self.write("nr-frame-generation/vendor/ofxr/manifest.json", json.dumps({
            "repository": "djules75/OFXR-Bridge",
            "commit": "07449429c139e5d2070b6f0855ed5323de7cee00",
            "files": {"source.cpp": hashlib.sha256(content.encode()).hexdigest()},
        }) + "\n")

    def test_manifest_vendor_preserves_format_but_still_checks_source(self):
        self.vendor_manifest("int  inherited;\n")
        self.assert_passes()
        self.vendor_manifest("int  inherited; \n")
        self.assert_rejects("whitespace")

    def test_manifest_vendor_rejects_modified_content(self):
        self.vendor_manifest("int  inherited;\n")
        self.write("nr-frame-generation/vendor/ofxr/source.cpp", "int modified;\n")
        self.assert_rejects("vendor identity")

    def test_manifest_vendor_rejects_nonmanifest_file(self):
        self.vendor_manifest("int inherited;\n")
        self.write("nr-frame-generation/vendor/ofxr/new.cpp", "int additional;\n")
        self.assert_rejects("vendor identity")

    def test_case_collision_in_index_fails_even_for_vendor(self):
        blob = self.git("hash-object", "-w", "--stdin", input=b"text\n").strip().decode()
        for name in ("external/Header.h", "external/header.h"):
            self.git("update-index", "--add", "--cacheinfo", f"100644,{blob},{name}")
        self.assert_rejects("case collision")

    def test_generated_artifact_is_rejected_even_when_force_added(self):
        self.write("packages/generated.txt", "not source\n")
        self.git("add", "--force", "packages/generated.txt")
        self.assert_rejects("artifact")

    def test_ignored_build_output_is_not_a_publication_candidate(self):
        self.write("bin/generated.dll", "local output\n")
        self.assert_passes()

    def test_changed_inherited_binary_is_rejected(self):
        (self.repo / "upstream.dll").write_bytes(b"MZ\0baseline")
        self.commit()
        self.git("branch", "-f", "main", "HEAD")
        (self.repo / "upstream.dll").write_bytes(b"MZ\0changed")
        self.assert_rejects("artifact")

    def test_real_formatter_error_cannot_report_success(self):
        self.write("new.cpp", "int value;\n")
        self.write(".clang-format", "InvalidFormatOption: true\n")
        self.assert_rejects("formatter command failed")

    def test_unchanged_inherited_binary_is_allowed_but_new_binary_is_not(self):
        (self.repo / "upstream.dll").write_bytes(b"MZ\0baseline")
        self.commit()
        self.git("branch", "-f", "main", "HEAD")
        self.assert_passes()
        (self.repo / "new.dll").write_bytes(b"MZ\0new")
        self.assert_rejects("artifact")

    def test_binary_without_known_extension_is_rejected(self):
        (self.repo / "payload").write_bytes(b"\0private payload")
        self.assert_rejects("binary")

    def documentation_png(self):
        def chunk(kind, data):
            return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(b"\x00\x14\x28\x3c\xff")) + chunk(b"IEND", b""))

    def test_documentation_png_is_allowed(self):
        for name in (
            "controls-overview.png", "controls-fg-only.png", "controls-game-profile.png", "controls-game-picker.png"
        ):
            image = self.repo / "docs/images" / name
            image.parent.mkdir(parents=True, exist_ok=True)
            image.write_bytes((SCRIPT.parent.parent / "docs/images" / name).read_bytes())
        self.assert_passes()

    def test_image_exception_rejects_other_paths_and_malformed_payloads(self):
        png = self.documentation_png()
        corrupt = bytearray(png)
        corrupt[-1] ^= 1
        for path, data in (
            ("outside.png", png),
            ("docs/images/unreviewed.png", png),
            ("docs/images/controls-overview.png", png),
            ("docs/images/executable.png", b"MZ\0executable"),
            ("docs/images/header-only.png", png[:8]),
            ("docs/images/truncated.png", png[:-1]),
            ("docs/images/corrupt.png", bytes(corrupt)),
            ("docs/images/trailing.png", png + b"MZ\0payload"),
        ):
            with self.subTest(path=path):
                image = self.repo / path
                image.parent.mkdir(parents=True, exist_ok=True)
                image.write_bytes(data)
                try:
                    self.assert_rejects("binary")
                finally:
                    image.unlink()

    def test_secret_screen_reports_category_without_echoing_value(self):
        token = "gh" + "p_" + "a" * 36
        self.write("config.txt", token + "\n")
        code, output = self.check()
        self.assertNotEqual(code, 0, output)
        self.assertIn("secret", output)
        self.assertNotIn(token, output)

    def test_personal_machine_path_is_rejected(self):
        path = "C:" + "/Users/" + "PrivatePerson/Documents/file"
        self.write("config.txt", path + "\n")
        self.assert_rejects("machine path")

    def test_missing_formatter_fails_if_cpp_changed(self):
        self.write("new.cpp", "int value;\n")
        self.assert_rejects("formatter", "--clang-format", str(self.repo / "missing-tool"))

    def test_wrong_formatter_version_is_rejected(self):
        self.write("new.cpp", "int value;\n")
        self.assert_rejects("22.1.1", "--clang-format", sys.executable)


class WorkflowBaselineTests(unittest.TestCase):
    """Exercise the same baseline selection that the GitHub runner executes."""

    workflow = SCRIPT.parents[1] / ".github/workflows/community-validation.yml"

    def test_hygiene_default_matches_ci(self):
        spec = importlib.util.spec_from_file_location("hygiene_cli", SCRIPT)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.assertIn(f"REVIEW_BASE: {module.NR_BASELINE}", self.workflow.read_text(encoding="utf-8"))

    def test_diagnostics_use_event_base_or_first_parent(self):
        lines = self.workflow.read_text(encoding="utf-8").splitlines(keepends=True)
        step = next(i for i, line in enumerate(lines) if line.strip() == "id: base")
        start = lines.index("        run: |\n", step) + 1
        end = next(i for i in range(start, len(lines)) if lines[i].startswith("      - "))
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            script = directory / "base.ps1"
            script.write_text(textwrap.dedent("".join(lines[start:end])), encoding="utf-8")
            output = directory / "output.txt"
            shell = shutil.which("pwsh") or shutil.which("powershell")
            self.assertIsNotNone(shell)

            def git(*args):
                return subprocess.check_output(["git", *args], cwd=directory, text=True).strip()

            git("init", "--initial-branch=main", "--quiet")
            revisions = []
            for message in ("base", "parent", "candidate"):
                git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                    "commit", "--allow-empty", "-m", message, "--quiet")
                revisions.append(git("rev-parse", "HEAD"))
            for base, expected in [(revisions[0], revisions[0]), ("", revisions[1]),
                                   ("0" * 40, revisions[1]), ("missing", None)]:
                with self.subTest(base=base):
                    output.write_bytes(b"")
                    result = subprocess.run(
                        [shell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script)],
                        cwd=directory, capture_output=True, text=True, timeout=15,
                        env=dict(os.environ, BASE_REF=base, GITHUB_OUTPUT=str(output)),
                    )
                    if expected is None:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertEqual(output.read_bytes(), b"")
                    else:
                        self.assertEqual(result.returncode, 0, result.stderr)
                        raw = output.read_bytes()
                        encoding = "utf-16" if raw.startswith(b"\xff\xfe") else "utf-8-sig"
                        self.assertEqual(raw.decode(encoding).strip(), f"sha={expected}")


class WorkflowDiagnosticTests(unittest.TestCase):
    """Run the workflow's actual diagnostic gate with controlled compiler logs."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.powershell = shutil.which("pwsh") or shutil.which("powershell")
        self.assertIsNotNone(self.powershell, "PowerShell is required to exercise the Windows CI gate")
        workflow = SCRIPT.parents[1] / ".github/workflows/community-validation.yml"
        lines = workflow.read_text(encoding="utf-8").splitlines(keepends=True)
        # The final workflow step is the standalone comparison payload, not a test copy.
        last_run = max(index for index, line in enumerate(lines) if line.strip() == "run: |")
        self.payload = self.directory / "compare.ps1"
        self.payload.write_text(textwrap.dedent("".join(lines[last_run + 1:])), encoding="utf-8")

    def compare(self, baseline, candidate):
        for name, content in (("baseline", baseline), ("candidate", candidate)):
            folder = self.directory / name / "bin/community/analyze/x64/ReleaseBundle"
            folder.mkdir(parents=True, exist_ok=True)
            (folder / "build.log").write_text(content, encoding="utf-8")
        return subprocess.run(
            [self.powershell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(self.payload)],
            cwd=self.directory, capture_output=True, text=True,
            env=dict(os.environ, BUILD_PLATFORM="x64", BUILD_CONFIGURATION="ReleaseBundle"),
        )

    def test_location_only_changes_do_not_introduce_diagnostics(self):
        result = self.compare(
            "runtime.cpp(10): warning C6246: Local hides outer at line '8'.: Lines: 8\n",
            "runtime.cpp(30): warning C6246: Local hides outer at line '20'.: Lines: 20\n",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS", result.stdout)

    def test_new_diagnostic_fails_the_gate(self):
        result = self.compare("", "runtime.cpp(10): warning C6001: Uninitialized value.\n")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NEW DIAGNOSTIC", result.stdout)

    def test_increased_occurrences_fail_the_gate(self):
        result = self.compare(
            "runtime.cpp(10): warning C6001: Uninitialized value.\n",
            "runtime.cpp(10): warning C6001: Uninitialized value.\nruntime.cpp(20): warning C6001: Uninitialized value.\n",
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NEW DIAGNOSTIC", result.stdout)

    def test_unrecognized_warning_cannot_be_silently_dropped(self):
        result = self.compare("", "unexpected warning C6001 without a source location\n")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Unparsed diagnostic", result.stderr)

    def test_uncoded_msbuild_warning_cannot_be_silently_dropped(self):
        result = self.compare("", "project.vcxproj(42,5): warning : New uncoded MSBuild warning.\n")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Unparsed diagnostic", result.stderr)
        self.assertNotIn("PASS:", result.stdout)

    def test_same_command_line_warning_matches_baseline(self):
        warning = "     1>cl : command line  warning D9025: overriding '/analyze-' with '/analyze'\n"
        result = self.compare(warning, warning)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("1 candidate diagnostic identities", result.stdout)

    def test_added_command_line_warning_fails_the_gate(self):
        result = self.compare("", "     1>cl : command line  warning D9025: overriding '/analyze-' with '/analyze'\n")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NEW DIAGNOSTIC", result.stdout)
        self.assertIn("d9025", result.stdout)

    def test_increased_command_line_warning_occurrences_fail_the_gate(self):
        warning = "     1>cl : command line  warning D9025: overriding '/analyze-' with '/analyze'\n"
        result = self.compare(warning, warning * 2)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NEW DIAGNOSTIC", result.stdout)
        self.assertIn("(2 vs 1)", result.stdout)

    def test_uncoded_command_line_warning_cannot_be_silently_dropped(self):
        result = self.compare("", "     1>cl : command line  warning : New uncoded compiler warning.\n")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Unparsed diagnostic", result.stderr)
        self.assertNotIn("PASS:", result.stdout)


class WorkflowRuntimeDependencyTests(unittest.TestCase):
    """A corrupt download must fail the actual staging payload before extraction."""

    def test_bad_vulkan_archive_checksum_prevents_extraction(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            download = directory / "corrupt-download.zip"
            download.write_bytes(b"not the pinned runtime archive")
            workflow = SCRIPT.parents[1] / ".github/workflows/community-validation.yml"
            lines = workflow.read_text(encoding="utf-8").splitlines(keepends=True)
            step = next(index for index, line in enumerate(lines) if line.strip() ==
                        "- name: Stage pinned Vulkan loader for CPU regressions")
            start = next(index for index in range(step + 1, len(lines)) if lines[index].strip() == "run: |") + 1
            end = next(index for index in range(start, len(lines)) if lines[index].startswith("      - "))
            payload = directory / "stage.ps1"
            # Replace only HTTP delivery; the real pinned digest and extraction code execute unchanged.
            payload.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "function Invoke-WebRequest([string]$Uri, [string]$OutFile) {\n"
                "  Copy-Item -LiteralPath $env:DOWNLOAD_FIXTURE -Destination $OutFile\n}\n"
                + textwrap.dedent("".join(lines[start:end])), encoding="utf-8",
            )
            powershell = shutil.which("pwsh") or shutil.which("powershell")
            self.assertIsNotNone(powershell, "PowerShell is required to exercise the Windows CI gate")
            result = subprocess.run(
                [powershell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(payload)],
                cwd=directory, capture_output=True, text=True, timeout=15,
                env=dict(os.environ, RUNNER_TEMP=str(directory), DOWNLOAD_FIXTURE=str(download)),
            )
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("Vulkan loader archive checksum mismatch", result.stderr)
            self.assertFalse((directory / "bin").exists(), "No application directory may be staged before checksum validation")


class WorkflowRegressionTests(unittest.TestCase):
    """Run the workflow's actual function through Windows' native child boundary."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        (self.directory / "bin/community").mkdir(parents=True)
        self.powershell = shutil.which("pwsh") or shutil.which("powershell")
        self.assertIsNotNone(self.powershell, "PowerShell is required to exercise the Windows CI gate")
        workflow = SCRIPT.parents[1] / ".github/workflows/community-validation.yml"
        lines = workflow.read_text(encoding="utf-8").splitlines(keepends=True)
        start = next(index for index, line in enumerate(lines) if line.lstrip().startswith("function Invoke-Regression("))
        end = next(index for index in range(start + 1, len(lines)) if lines[index].lstrip().startswith("Invoke-Regression "))
        self.payload = self.directory / "regression.ps1"
        self.payload.write_text(
            "$ErrorActionPreference = 'Stop'\n" + textwrap.dedent("".join(lines[start:end]))
            # cmd.exe parses quoted switches differently from ordinary native argv.
            # The native Python launcher forwards the real cmd child's streams and exit unchanged.
            + "Invoke-Regression $env:REGRESSION_LAUNCHER @('-c', "
            + '"import os, subprocess, sys; sys.exit(subprocess.call('
            + "[os.environ['ComSpec'], '/d', '/c', os.environ['REGRESSION_COMMAND']]))\") 'controlled'\n",
            encoding="utf-8",
        )

    def invoke(self, command):
        return subprocess.run(
            [self.powershell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(self.payload)],
            cwd=self.directory, capture_output=True, text=True, timeout=15,
            env=dict(os.environ, REGRESSION_COMMAND=command, REGRESSION_LAUNCHER=sys.executable),
        )

    def assert_diagnostic(self, result, code, hexadecimal, stdout_bytes=None, stderr_bytes=None):
        self.assertIn(f"ExitCode={code} ({hexadecimal})", result.stdout)
        for stream, expected in (("stdout", stdout_bytes), ("stderr", stderr_bytes)):
            actual = (self.directory / f"bin/community/controlled.{stream}.log").stat().st_size
            self.assertIn(f"{stream}Bytes={actual}", result.stdout)
            if expected is not None:
                self.assertEqual(actual, expected)

    def test_pass_marker_and_zero_exit_succeed_with_diagnostics(self):
        result = self.invoke("echo PASS: native control")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS: native control", result.stdout)
        self.assert_diagnostic(result, 0, "0x00000000", stderr_bytes=0)

    def test_empty_zero_exit_is_rejected_with_diagnostics(self):
        result = self.invoke("exit /b 0")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Regression failed: controlled", result.stderr)
        self.assert_diagnostic(result, 0, "0x00000000", 0, 0)

    def test_empty_nonzero_exit_is_rejected_with_diagnostics(self):
        result = self.invoke("exit /b 7")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Regression failed: controlled", result.stderr)
        self.assert_diagnostic(result, 7, "0x00000007", 0, 0)

    def test_empty_high_bit_exit_preserves_status_bits(self):
        result = self.invoke("exit /b -1073741515")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Regression failed: controlled", result.stderr)
        self.assert_diagnostic(result, -1073741515, "0xC0000135", 0, 0)

    def test_pass_marker_cannot_override_nonzero_exit(self):
        result = self.invoke("echo PASS: native control & exit /b 7")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS: native control", result.stdout)
        self.assertIn("Regression failed: controlled", result.stderr)
        self.assert_diagnostic(result, 7, "0x00000007", stderr_bytes=0)

    def test_error_markers_cannot_override_zero_exit_and_pass(self):
        for marker in ("FAIL", "ERROR"):
            with self.subTest(marker=marker):
                result = self.invoke(f"echo PASS: native control & echo {marker}: rejected 1>&2 & exit /b 0")
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("Regression failed: controlled", result.stderr)
                self.assertIn(f"{marker}: rejected", result.stdout)
                self.assertGreater((self.directory / "bin/community/controlled.stderr.log").stat().st_size, 0)
                self.assert_diagnostic(result, 0, "0x00000000")


class BuildHelperPathTests(unittest.TestCase):
    """Exercise PowerShell 5.1's real native argument boundary and MSBuild."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.directory = Path(cls.temp.name)
        cls.source = cls.directory / "source with spaces"
        project_folder = cls.source / "virtualdesktop-openxr"
        project_folder.mkdir(parents=True)
        cls.helper = SCRIPT.parent / "Build-CommunityRuntime.ps1"
        cls.powershell = shutil.which("powershell.exe")
        if cls.powershell is None:
            raise AssertionError("Windows PowerShell 5.1 is required for native path regression tests")
        vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
        result = subprocess.run(
            [str(vswhere), "-latest", "-products", "*", "-requires",
             "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-find", r"MSBuild\**\Bin\MSBuild.exe"],
            capture_output=True, text=True, check=True,
        )
        cls.msbuild = result.stdout.splitlines()[0]
        # An actual v143 C project provides a small native argv probe, not a mocked launcher.
        (project_folder / "argument-probe.c").write_text(
            '#include <stdio.h>\n#include "commit.h"\n'
            'int main(int argc, char** argv) {\n'
            '    printf("COMMIT:%s\\n", RuntimeCommitHash);\n'
            '    printf("COMPILER:%d\\n", _MSC_VER);\n'
            '    for (int i = 0; i < argc; ++i) printf("ARGV:%s\\n", argv[i]);\n'
            '    return 0;\n}\n', encoding="utf-8",
        )
        cls.project = project_folder / "virtualdesktop-openxr.vcxproj"
        cls.project.write_text(textwrap.dedent("""\
            <Project DefaultTargets="Build" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
              <ItemGroup Label="ProjectConfigurations">
                <ProjectConfiguration Include="ReleaseBundle|x64">
                  <Configuration>ReleaseBundle</Configuration><Platform>x64</Platform>
                </ProjectConfiguration>
              </ItemGroup>
              <PropertyGroup Label="Globals"><WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion></PropertyGroup>
              <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />
              <PropertyGroup Label="Configuration">
                <ConfigurationType>Application</ConfigurationType><PlatformToolset>v143</PlatformToolset>
              </PropertyGroup>
              <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />
              <PropertyGroup><TargetName>argument-probe</TargetName></PropertyGroup>
              <ItemDefinitionGroup>
                <ClCompile><AdditionalIncludeDirectories>$(IntDir)</AdditionalIncludeDirectories></ClCompile>
                <Link><SubSystem>Console</SubSystem></Link>
                <PreBuildEvent><Command>exit /b 77</Command></PreBuildEvent>
                <PostBuildEvent><Command>exit /b 78</Command></PostBuildEvent>
              </ItemDefinitionGroup>
              <ItemGroup><ClCompile Include="argument-probe.c" /></ItemGroup>
              <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />
            </Project>
            """), encoding="utf-8",
        )
        for args in (
            ("init", "--initial-branch=main"),
            ("config", "user.name", "Build Helper Test"),
            ("config", "user.email", "build-helper@example.invalid"),
            ("add", "--all"), ("commit", "-m", "native argument fixture"),
        ):
            subprocess.run(["git", "-C", str(cls.source), *args], capture_output=True, check=True)
        cls.commit = subprocess.run(
            ["git", "-C", str(cls.source), "rev-parse", "HEAD"], capture_output=True, text=True, check=True,
        ).stdout.strip()
        bootstrap = cls.directory / "bootstrap output with spaces"
        objects = bootstrap / "obj"
        objects.mkdir(parents=True)
        (objects / "commit.h").write_text('const char* RuntimeCommitHash = "bootstrap";\n', encoding="ascii")
        result = subprocess.run(
            [cls.msbuild, str(cls.project), "/t:Rebuild", "/nologo", "/v:minimal",
             "/p:Configuration=ReleaseBundle", "/p:Platform=x64",
             f"/p:SolutionDir={cls.source.as_posix()}/", f"/p:OutDir={bootstrap.as_posix()}/",
             f"/p:IntDir={objects.as_posix()}/", "/p:PreBuildEventUseInBuild=false",
             "/p:PostBuildEventUseInBuild=false"], capture_output=True, text=True,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.probe = bootstrap / "argument-probe.exe"
        if not cls.probe.is_file():
            raise AssertionError("Actual MSBuild did not create the native argument probe")

    def invoke_helper(self, msbuild, output):
        return subprocess.run(
            [self.powershell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(self.helper),
             "-SourceDirectory", str(self.source), "-OutputDirectory", str(output), "-MsBuildPath", str(msbuild)],
            capture_output=True, text=True,
        )

    def test_powershell_51_preserves_native_directory_arguments_with_spaces(self):
        output = self.directory / "probe output with spaces"
        result = self.invoke_helper(self.probe, output)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        arguments = [line.removeprefix("ARGV:") for line in result.stdout.splitlines() if line.startswith("ARGV:")]
        # .NET can expand Windows short-path aliases (e.g. the hosted runner's TEMP).
        # Require intact native arguments for the same physical directories, not identical spellings.
        for name, directory in (("SolutionDir", self.source), ("OutDir", output), ("IntDir", output / "obj")):
            prefix = f"/p:{name}="
            values = [argument[len(prefix):] for argument in arguments if argument.startswith(prefix)]
            self.assertEqual(len(values), 1, arguments)
            self.assertTrue(values[0].endswith("/"), values[0])
            self.assertNotIn("\\", values[0])
            self.assertTrue(os.path.samefile(values[0], directory), (values[0], str(directory)))
        self.assertIn("/p:PreBuildEventUseInBuild=false", arguments)
        self.assertIn("/p:PostBuildEventUseInBuild=false", arguments)

    def test_actual_msbuild_accepts_spaced_source_and_output_directories(self):
        output = self.directory / "actual build output with spaces"
        result = self.invoke_helper(self.msbuild, output)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        executable = output / "argument-probe.exe"
        self.assertTrue(executable.is_file(), result.stdout + result.stderr)
        run = subprocess.run([str(executable)], capture_output=True, text=True, check=True)
        self.assertIn(f"COMMIT:{self.commit}", run.stdout)
        self.assertTrue((output / "obj/argument-probe.obj").is_file())
        self.assertTrue((output / "build.log").is_file())

    def test_default_build_uses_msvc_1451(self):
        output = self.directory / "default compiler output"
        result = self.invoke_helper(self.msbuild, output)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        run = subprocess.run([str(output / "argument-probe.exe")], capture_output=True, text=True, check=True)
        self.assertIn("COMPILER:1951", run.stdout)

    def test_fixture_rejects_mismatched_compiler_before_compiling(self):
        vcvars = Path(self.msbuild).parents[3] / "VC/Auxiliary/Build/vcvars64.bat"
        objects = self.directory / "empty fixture objects"
        objects.mkdir()
        batch = self.directory / "mismatched compiler.cmd"
        helper = SCRIPT.parent.parent / "tests/vr_input_build.ps1"
        batch.write_text(
            f'@echo off\ncall "{vcvars}" -vcvars_ver=14.51.36231 >nul\n'
            'if errorlevel 1 exit /b %errorlevel%\n'
            f'"{self.powershell}" -NoProfile -ExecutionPolicy Bypass -File "{helper}" '
            f'-Toolset v143 -RuntimeObjectDirectory "{objects}"\n'
            'exit /b %errorlevel%\n', encoding="utf-8",
        )
        run = subprocess.run([os.environ["COMSPEC"], "/d", "/c", str(batch)], capture_output=True, text=True)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("requires MSVC 14.44.35207", run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
