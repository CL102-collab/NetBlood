#!/usr/bin/env python3
"""Regression checks for CI test gates and release packaging."""

import copy
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import yaml

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
GAMES = {"netblood", "rednukem"}
BROWSER_PACKAGE = "netblood-browser.zip"
LINUX_TARGETS = {
    ("x86_64", "linux/amd64", "standard"), ("i686", "linux/386", "standard"),
    ("i686-nosse2", "linux/386", "nosse2"), ("armhf", "linux/arm/v7", "standard"),
    ("arm64", "linux/arm64", "standard"),
}
COMMON_LINUX_TARGETS = {("x86_64", "linux/amd64", "standard")}
TARGETS = {
    "windows-x86_64", "windows-i686", "windows-xp-i686-nosse2", "windows-arm64",
    *(f"linux-{arch}-appimage" for arch, _, _ in LINUX_TARGETS),
    "macos-universal", "freebsd-amd64", "netbsd-i386-nosse2", "browser",
}
CHECKOUT_REVISION = "${{ github.sha }}"
PREPARED_VERSION = "${{ needs.prepare.outputs.version }}"
READ_PERMISSIONS = {"contents": "read"}
STANDALONE_JOB = "validate-standalone"
REDNUKEM_SHAREWARE_SUITES = {"rednukem-network", "rednukem-discord-presence"}
APPIMAGE_VERSION_COMMAND = 'APPIMAGE_VERSION="$(python3 platform/ci/package.py appimage-version)"'
VALIDATE_VERSION_COMMAND = 'python3 platform/ci/package.py appimage-version --version "$RELEASE_VERSION"'
VERIFY_PACKAGES_COMMAND = 'python3 platform/ci/package.py verify-release --directory dist --version "$APPIMAGE_VERSION"'
CREATE_DRAFT_COMMAND = 'gh api --method POST "$repository/releases"'


def load_runner():
    spec = importlib.util.spec_from_file_location("ci_validate", ROOT / "platform/ci/validate.py")
    runner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runner)
    return runner


def check_workflows(build, publish):
    assert set(build["on"]) == {"pull_request", "workflow_dispatch", "workflow_call"}, "unexpected build trigger"
    assert build["on"]["workflow_dispatch"]["inputs"] == {
        "build_uncommon": {"description": "Build uncommon", "type": "boolean", "default": False},
    }, "manual Build must use the snapshot version and default to common packages"
    assert set(publish["on"]) == {"workflow_dispatch"}, "release must require manual dispatch"
    assert publish["name"] == "Release", "incorrect name for the manual release workflow"
    for spec in (build["on"]["workflow_call"], publish["on"]["workflow_dispatch"]):
        assert set(spec["inputs"]) == {"version"}, "unexpected workflow inputs"
        version = spec["inputs"]["version"]
        assert version["type"] == "string" and version["required"] is True, "version must be a required string"
        assert "default" not in version, "version must be supplied explicitly"
    assert build["permissions"] == READ_PERMISSIONS, "build has unnecessary token permissions"
    assert publish["permissions"] == READ_PERMISSIONS, "publication has workflow-wide write permission"
    jobs = build["jobs"]
    package_targets = next(step for step in jobs[STANDALONE_JOB]["steps"] if step.get("id") == "package-targets")
    assert package_targets["env"]["PACKAGE_SET"] == (
        "${{ (inputs.version != '' || inputs.build_uncommon) && 'full' || 'common' }}"
    ), "all targets must be built for releases and manual opt-ins"
    assert jobs[STANDALONE_JOB]["outputs"] == {
        "package_set": "${{ steps.package-targets.outputs.package_set }}",
        "appimage_targets": "${{ steps.package-targets.outputs.appimage_targets }}",
    }, "package selection outputs are missing"
    assert jobs["netbsd"]["if"] == "needs.validate-standalone.outputs.package_set == 'full'", (
        "NetBSD must only be packaged in full builds")
    assert "browser" in jobs, "missing browser package job"
    browser = jobs["browser"]
    assert not browser.get("if") and not browser.get("strategy", {}).get("matrix"), (
        "both package sets must build a single browser archive")
    browser_paths = [step["with"].get("path") for step in browser["steps"]
                     if step.get("uses", "").startswith("actions/upload-artifact@")
                     and step.get("with", {}).get("name") == "package-browser"]
    assert browser_paths == [f"dist/{BROWSER_PACKAGE}"], "wrong browser package artifact"

    def ancestors(name, visiting=()):
        assert name not in visiting, "cyclic job dependency"
        needs = jobs[name].get("needs", [])
        if isinstance(needs, str):
            needs = [needs]
        result = set(needs)
        for dependency in needs:
            assert dependency in jobs, f"unknown dependency: {dependency}"
            result.update(ancestors(dependency, visiting + (name,)))
        return result

    artifacts = set()
    for name, job in jobs.items():
        platform = str(job.get("runs-on", "")) + str(job.get("container", ""))
        assert "windows" not in platform.lower(), f"Windows CI image in job {name}"
        uploads = [step.get("with", {}).get("name", "") for step in job.get("steps", [])
                   if step.get("uses", "").startswith("actions/upload-artifact@")]
        packages = [item for item in uploads if item.startswith("package-")]
        if not packages:
            continue
        assert {STANDALONE_JOB, "tests"} <= ancestors(name), f"ungated package job: {name}"
        assert not job.get("continue-on-error"), f"allowed package failure: {name}"
        assert "always(" not in str(job.get("if", "")), f"package job bypasses failure: {name}"
        matrix = job.get("strategy", {}).get("matrix", {})
        targets = matrix.get("target", [])
        if name == "linux":
            assert targets == "${{ fromJSON(needs.validate-standalone.outputs.appimage_targets) }}", (
                "the Linux matrix must use the selected targets")
            assert packages == ["package-${{ matrix.game }}-linux-${{ matrix.target.arch }}-appimage"], (
                "wrong Linux artifact names")
            targets = [f"linux-{arch}-appimage" for arch, _, _ in LINUX_TARGETS]
        for package in packages:
            if "${{ matrix.target" in package:
                assert set(matrix["game"]) == GAMES, f"missing game in package matrix: {name}"
                assert "${{ matrix.game }}" in package, f"game artifact names collide: {name}"
                artifacts.update(targets)
            else:
                artifacts.add(package.removeprefix("package-"))
    assert artifacts == TARGETS, f"wrong package set: {artifacts ^ TARGETS}"
    assert STANDALONE_JOB in ancestors("tests"), "integration tests bypass standalone validation"
    runner = load_runner()
    expected = (set(runner.ASSET_FREE_SUITES) - {"unit"}) | REDNUKEM_SHAREWARE_SUITES
    assert set(jobs["tests"]["strategy"]["matrix"]["suite"]) == expected, "wrong CI test shards"
    for name in (STANDALONE_JOB, "tests"):
        assert not jobs[name].get("continue-on-error"), f"allowed test failure: {name}"
        for step in jobs[name]["steps"]:
            assert not step.get("continue-on-error"), f"allowed test step failure: {name}"
    commands = "\n".join(step.get("run", "") for step in jobs[STANDALONE_JOB]["steps"])
    assert "--suite unit" in commands, "missing standalone validation gate"
    local_suites = set(runner.SUITES) - set(runner.ASSET_FREE_SUITES)
    assert not any(f"--suite {suite}" in commands for suite in local_suites), "game-data test in standalone validation"

    assert {"windows", "linux", "macos", "freebsd", "netbsd", "browser"} <= ancestors("packages-complete"), (
        "incomplete package gate")
    assert jobs["macos"]["runs-on"] == "ubuntu-latest", "macOS packaging must cross-build on the default Ubuntu runner"
    assert not jobs["packages-complete"].get("continue-on-error"), "complete-package gate permits failure"
    assert jobs["packages-complete"]["if"] == "${{ !cancelled() && !failure() }}", (
        "package verification must tolerate intentional skips and reject failures")
    gate_steps = [step for step in jobs["packages-complete"]["steps"]
                  if VERIFY_PACKAGES_COMMAND in step.get("run", "")]
    assert len(gate_steps) == 1, "versioned complete-package verification is missing"
    assert gate_steps[0]["env"]["PACKAGE_SET"] == "${{ needs.validate-standalone.outputs.package_set }}", (
        "package verification must use the selected package set")
    assert f'{VERIFY_PACKAGES_COMMAND} --package-set "$PACKAGE_SET"' in gate_steps[0]["run"], (
        "package verification omits the selected package set")
    for step in jobs["packages-complete"]["steps"]:
        assert not step.get("continue-on-error"), "complete-package verification permits failure"
    for name, job in jobs.items():
        assert job.get("permissions", READ_PERMISSIONS) == READ_PERMISSIONS, f"build job has extra permissions: {name}"

    linux_build = next(step for step in jobs["linux"]["steps"] if "docker buildx build" in step.get("run", ""))
    for step in (linux_build, gate_steps[0]):
        assert step["env"]["APPIMAGE_VERSION"] == "${{ inputs.version }}", "build uses the wrong AppImage version"
        assert APPIMAGE_VERSION_COMMAND in step["run"], "AppImage version is not resolved by the package tool"
    assert '--build-arg "APPIMAGE_VERSION=$APPIMAGE_VERSION"' in linux_build["run"], "build omits AppImage version"
    assert "PACKAGE_KIND" not in linux_build["run"], "wrong Linux build format"

    release_jobs = publish["jobs"]
    assert set(release_jobs) == {"prepare", "build", "release"}, "unexpected release jobs"
    for name, job in release_jobs.items():
        assert not job.get("if") and not job.get("continue-on-error"), f"release job can bypass its gate: {name}"
        for step in job.get("steps", []):
            assert not step.get("if") and not step.get("continue-on-error"), f"release step can bypass its gate: {name}"

    prepare = release_jobs["prepare"]
    assert prepare.get("permissions", READ_PERMISSIONS) == READ_PERMISSIONS, "version preparation has extra permissions"
    checkout = next(step for step in prepare["steps"] if step.get("uses", "").startswith("actions/checkout@"))
    assert checkout["with"]["ref"] == CHECKOUT_REVISION, "version preparation checks out wrong commit"
    validate = next(step for step in prepare["steps"] if step.get("id") == "version")
    assert validate["env"]["RELEASE_VERSION"] == "${{ inputs.version }}", "validation uses the wrong version"
    assert VALIDATE_VERSION_COMMAND in validate["run"], "release version is not validated by the package tool"
    assert prepare["outputs"]["version"] == "${{ steps.version.outputs.version }}", "wrong prepared version output"

    caller = release_jobs["build"]
    assert caller["uses"] == "./.github/workflows/build.yml", "release must reuse the complete Build workflow"
    assert caller["needs"] == "prepare", "release builds before validating the version"
    assert caller["with"]["version"] == PREPARED_VERSION, "release builds with the wrong version"
    assert caller["permissions"] == READ_PERMISSIONS, "release build has extra permissions"

    release_permissions = {"actions": "read", "contents": "write"}
    release = release_jobs["release"]
    assert release["permissions"] == release_permissions, "wrong publication token permissions"
    assert set(release["needs"]) == {"prepare", "build"}, "publication bypasses the complete-package gate"
    steps = release["steps"]
    checkout = next(step for step in steps if step.get("uses", "").startswith("actions/checkout@"))
    assert checkout["with"]["ref"] == CHECKOUT_REVISION, "release checks out wrong commit"
    download = next(step for step in steps if step.get("uses", "").startswith("actions/download-artifact@"))
    assert download["with"]["run-id"] == "${{ github.run_id }}", "release downloads wrong workflow run"
    assert download["with"]["pattern"] == "package-*", "release includes test data"
    verification = next(step for step in steps if step.get("run") == VERIFY_PACKAGES_COMMAND)
    assert verification["env"]["APPIMAGE_VERSION"] == PREPARED_VERSION, "release verifies the wrong version"
    create = next(step for step in steps if CREATE_DRAFT_COMMAND in step.get("run", ""))
    assert create["env"]["APPIMAGE_VERSION"] == PREPARED_VERSION, "release creates the wrong version"
    assert create["env"]["SOURCE_REVISION"] == CHECKOUT_REVISION, "release tags the wrong commit"
    assert create["env"]["GH_TOKEN"] == "${{ secrets.RELEASE_TOKEN || github.token }}", "wrong publication token fallback"
    assert steps.index(download) < steps.index(verification) < steps.index(create), "publication bypasses verification"
    assert 'RELEASE_TAG="v$APPIMAGE_VERSION"' in create["run"], "release uses the wrong tag"
    assert '"ref=refs/tags/$RELEASE_TAG"' in create["run"], "release does not create its tag"
    assert "draft=true" in create["run"] and "draft=false" in create["run"], "release must upload assets as a draft"
    assert all(f"dist/{suffix}" in create["run"] for suffix in ("*.zip", "*.AppImage", "*.tar.xz", "SHA256SUMS")), (
        "release omits packages or checksums")
    assert "dist/*.deb" not in create["run"], "wrong Linux upload formats"
    commands = "\n".join(line for step in steps for line in step.get("run", "").splitlines()
                         if not line.lstrip().startswith("#"))
    assert commands.count(CREATE_DRAFT_COMMAND) == 1, "publication must create exactly one release"
    assert "gh release create" not in commands, "publication must publish the identified draft"
    assert "--clobber" not in commands, "publication overwrites existing assets"


class PipelineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = yaml.safe_load((ROOT / ".github/workflows/build.yml").read_text())
        cls.publish = yaml.safe_load((ROOT / ".github/workflows/publish.yml").read_text())

    def test_release_contract(self):
        check_workflows(self.build, self.publish)

    def test_missing_gate_is_rejected(self):
        for job in ("windows", "browser"):
            with self.subTest(job=job):
                broken = copy.deepcopy(self.build)
                broken["jobs"][job].pop("needs")
                with self.assertRaisesRegex(AssertionError, f"ungated package job: {job}"):
                    check_workflows(broken, self.publish)

    def test_browser_package_must_gate_completion(self):
        broken = copy.deepcopy(self.build)
        broken["jobs"]["packages-complete"]["needs"].remove("browser")
        with self.assertRaisesRegex(AssertionError, "incomplete package gate"):
            check_workflows(broken, self.publish)

    def test_missing_target_is_rejected(self):
        broken = copy.deepcopy(self.build)
        broken["jobs"]["windows"]["strategy"]["matrix"]["target"].pop()
        with self.assertRaises(AssertionError):
            check_workflows(broken, self.publish)

    def test_select_appimage_targets(self):
        step = next(step for step in self.build["jobs"][STANDALONE_JOB]["steps"]
                    if step.get("id") == "package-targets")
        with tempfile.TemporaryDirectory(prefix="netblood-package-targets-") as directory:
            output = Path(directory) / "output"
            cases = (("common", COMMON_LINUX_TARGETS), ("full", LINUX_TARGETS))
            for package_set, expected in cases:
                with self.subTest(package_set=package_set):
                    output.write_text("")
                    env = dict(os.environ, GITHUB_OUTPUT=str(output), PACKAGE_SET=package_set)
                    subprocess.run(["bash", "-eo", "pipefail", "-c", step["run"]], cwd=ROOT, env=env,
                                   check=True, timeout=10)
                    values = dict(line.split("=", 1) for line in output.read_text().splitlines())
                    self.assertEqual(values["package_set"], package_set)
                    targets = json.loads(values["appimage_targets"])
                    self.assertEqual(len(targets), len(expected))
                    self.assertEqual({(item["arch"], item["platform"], item["baseline"]) for item in targets}, expected)

    def test_verify_package_sets(self):
        common_suffixes = ("windows-x86_64.zip", "windows-i686.zip", "windows-xp-i686-nosse2.zip", "windows-arm64.zip",
                           "0.0.0-x86_64.AppImage", "macos-universal.zip", "freebsd-amd64.tar.xz")
        full_suffixes = (*common_suffixes, "netbsd-i386-nosse2.tar.xz",
                         *(f"0.0.0-{arch}.AppImage" for arch, _, _ in LINUX_TARGETS - COMMON_LINUX_TARGETS))
        with tempfile.TemporaryDirectory(prefix="netblood-package-verification-") as directory:
            dist = Path(directory)
            command = [sys.executable, str(ROOT / "platform/ci/package.py"), "verify-release", "--directory", directory]
            for package_set, suffixes in (("common", common_suffixes), ("full", full_suffixes)):
                with self.subTest(package_set=package_set):
                    expected = {f"{game}-{suffix}" for game in GAMES for suffix in suffixes} | {BROWSER_PACKAGE}
                    for name in expected:
                        (dist / name).write_bytes(b"mock package" * 100)
                    verify = [*command, "--package-set", package_set]
                    subprocess.run(verify, check=True, capture_output=True, timeout=10)
                    checksums = (dist / "SHA256SUMS").read_text().splitlines()
                    self.assertEqual({line.split("  ", 1)[1] for line in checksums}, expected)
                    if package_set == "common":
                        result = subprocess.run(command, capture_output=True, text=True, timeout=10)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("netbsd-i386-nosse2.tar.xz", result.stderr)
                    for name in (BROWSER_PACKAGE, "netblood-0.0.0-x86_64.AppImage"):
                        path = dist / name
                        contents = path.read_bytes()
                        path.unlink()
                        result = subprocess.run(verify, capture_output=True, text=True, timeout=10)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(f"missing=['{name}']", result.stderr)
                        path.write_bytes(contents)

    def test_missing_game_is_rejected(self):
        broken = copy.deepcopy(self.build)
        broken["jobs"]["linux"]["strategy"]["matrix"]["game"].remove("rednukem")
        with self.assertRaises(AssertionError):
            check_workflows(broken, self.publish)

    def test_missing_test_shard_is_rejected(self):
        for suite in sorted({"windows-runtime"} | REDNUKEM_SHAREWARE_SUITES):
            with self.subTest(suite=suite):
                broken = copy.deepcopy(self.build)
                broken["jobs"]["tests"]["strategy"]["matrix"]["suite"].remove(suite)
                with self.assertRaises(AssertionError):
                    check_workflows(broken, self.publish)

    def test_windows_runner_is_rejected(self):
        broken = copy.deepcopy(self.build)
        broken["jobs"]["windows"]["runs-on"] = "windows-latest"
        with self.assertRaises(AssertionError):
            check_workflows(broken, self.publish)

    def test_unpinned_release_run_is_rejected(self):
        broken = copy.deepcopy(self.publish)
        download = next(step for step in broken["jobs"]["release"]["steps"]
                        if step.get("uses", "").startswith("actions/download-artifact@"))
        download["with"]["run-id"] = "latest"
        with self.assertRaises(AssertionError):
            check_workflows(self.build, broken)

    def test_automatic_push_and_merge_queue_triggers_are_rejected(self):
        for trigger in ("push", "merge_group"):
            with self.subTest(trigger=trigger):
                broken = copy.deepcopy(self.build)
                broken["on"][trigger] = {}
                with self.assertRaises(AssertionError):
                    check_workflows(broken, self.publish)

    def test_release_event_does_not_trigger_build(self):
        broken = copy.deepcopy(self.build)
        broken["on"]["release"] = {"types": ["published"]}
        with self.assertRaises(AssertionError):
            check_workflows(broken, self.publish)

    def test_ungated_publication_is_rejected(self):
        mutations = (("release", "if", "always()"), ("release", "needs", ["prepare"]),
                     ("build", "needs", []))
        for job, key, value in mutations:
            with self.subTest(job=job, key=key):
                broken = copy.deepcopy(self.publish)
                broken["jobs"][job][key] = value
                with self.assertRaises(AssertionError):
                    check_workflows(self.build, broken)

    def test_independent_publication_trigger_is_rejected(self):
        broken = copy.deepcopy(self.publish)
        broken["on"]["workflow_run"] = {"workflows": ["Build"], "types": ["completed"]}
        with self.assertRaises(AssertionError):
            check_workflows(self.build, broken)

    def test_unpinned_release_commit_is_rejected(self):
        broken = copy.deepcopy(self.publish)
        checkout = next(step for step in broken["jobs"]["release"]["steps"]
                        if step.get("uses", "").startswith("actions/checkout@"))
        checkout["with"]["ref"] = "master"
        with self.assertRaises(AssertionError):
            check_workflows(self.build, broken)

    def test_extra_release_creation_or_overwrite_is_rejected(self):
        for command in (CREATE_DRAFT_COMMAND, 'gh release create "$RELEASE_TAG"',
                        'gh release upload --clobber "$RELEASE_TAG"'):
            with self.subTest(command=command):
                broken = copy.deepcopy(self.publish)
                broken["jobs"]["release"]["steps"][-1]["run"] += "\n" + command + "\n"
                with self.assertRaises(AssertionError):
                    check_workflows(self.build, broken)

    def test_non_release_write_permission_is_rejected(self):
        broken = copy.deepcopy(self.build)
        broken["jobs"]["tests"]["permissions"] = {"contents": "write"}
        with self.assertRaises(AssertionError):
            check_workflows(broken, self.publish)

    def test_release_version_preparation(self):
        step = next(step for step in self.publish["jobs"]["prepare"]["steps"] if step.get("id") == "version")
        with tempfile.TemporaryDirectory(prefix="netblood-release-version-") as directory:
            output = Path(directory) / "output"
            cases = (("1.2.3", True), ("0.0.0", True), ("v1.2.3", False), ("01.2.3", False),
                     ("1.2", False), ("1.2.3-rc.1", False), ("1.2.3\nextra=value", False), ("", False))
            for version, accepted in cases:
                with self.subTest(version=version):
                    output.write_text("")
                    env = dict(os.environ, GITHUB_OUTPUT=str(output), RELEASE_VERSION=version)
                    result = subprocess.run(["bash", "-eo", "pipefail", "-c", step["run"]], cwd=ROOT, env=env,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=10)
                    self.assertEqual(result.returncode == 0, accepted, result.stdout)
                    self.assertEqual(output.read_text(), f"version={version}\n" if accepted else "")

    def test_release_draft_assets_and_tag_gate(self):
        # Exercise the actual publication step against mock Git and GitHub commands.
        step = next(step for step in self.publish["jobs"]["release"]["steps"]
                    if CREATE_DRAFT_COMMAND in step.get("run", ""))
        revision = "a" * 40
        assets = [BROWSER_PACKAGE, "netblood-windows-x86_64.zip", "netblood-1.0.0-x86_64.AppImage",
                  "rednukem-freebsd-amd64.tar.xz", "SHA256SUMS"]
        release = {"id": 42, "tag_name": "v1.0.0", "draft": True,
                   "assets": [{"name": name, "state": "uploaded"} for name in assets]}
        published = {"id": 42, "tag_name": "v1.0.0", "draft": False, "immutable": True,
                     "html_url": "https://github.test/test/NetBlood/releases/tag/v1.0.0"}
        cases = (
            ("complete", {}, {}, "publish", True),
            ("wrong-checkout", {"CHECKOUT_REVISION": "b" * 40}, {}, None, False),
            ("existing-tag", {"FAIL_ACTION": "create-tag"}, {}, "create-tag", False),
            ("upload-failed", {"FAIL_ACTION": "upload:SHA256SUMS"}, {}, "upload:SHA256SUMS", False),
            ("moved-tag", {"TAG_REVISION": "b" * 40}, {}, "verify-tag", False),
            ("already-published", {}, {"draft": False}, "verify-draft", False),
            ("renamed-tag", {}, {"tag_name": "v2.0.0"}, "verify-draft", False),
            ("missing-asset", {}, {"assets": release["assets"][:-1]}, "verify-draft", False),
            ("wrong-asset", {}, {"assets": [*release["assets"][:-1], {"name": "stray.zip", "state": "uploaded"}]},
             "verify-draft", False),
            ("deleted-draft", {"FAIL_ACTION": "verify-draft"}, {}, "verify-draft", False),
            ("mutable-release", {"PUBLISHED_JSON": json.dumps(dict(published, immutable=False))}, {}, "publish", False),
            ("immutable-string", {"PUBLISHED_JSON": json.dumps(dict(published, immutable="true"))}, {}, "publish", False),
            ("unknown-immutability", {"PUBLISHED_JSON": json.dumps({k: v for k, v in published.items() if k != "immutable"})},
             {}, "publish", False),
            ("still-draft", {"PUBLISHED_JSON": json.dumps(dict(published, draft=True))}, {}, "publish", False),
            ("missing-release-url", {"PUBLISHED_JSON": json.dumps(dict(published, html_url=""))}, {}, "publish", False),
        )
        with tempfile.TemporaryDirectory(prefix="netblood-release-gate-") as directory:
            directory = Path(directory)
            dist = directory / "dist"
            dist.mkdir()
            for name in assets:
                (dist / name).write_bytes(b"mock package")
            log = directory / "api.log"
            stub = """#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys

def record(action):
    with Path(os.environ["API_LOG"]).open("a") as log:
        print(action, file=log)
    if action == os.environ.get("FAIL_ACTION"):
        raise SystemExit(1)

if Path(sys.argv[0]).name == "git":
    assert sys.argv[1:] == ["rev-parse", "HEAD"]
    print(os.environ["CHECKOUT_REVISION"])
    raise SystemExit(0)

args = sys.argv[1:]
assert args.pop(0) == "api"
assert os.environ.get("GH_TOKEN") == "publication-token"
method = "GET"
if args[0] == "--method":
    _, method = args[:2]
    del args[:2]
endpoint = args.pop(0)
repository = "repos/" + os.environ["GITHUB_REPOSITORY"]
tag = "v" + os.environ["APPIMAGE_VERSION"]
draft = repository + "/releases/42"
upload_url = "https://uploads.github.test/" + draft + "/assets"
fields = dict(args[index + 1].split("=", 1) for index, value in enumerate(args) if value in ("-f", "-F"))

if (method, endpoint) == ("POST", repository + "/git/refs"):
    assert fields == {"ref": "refs/tags/" + tag, "sha": os.environ["SOURCE_REVISION"]}
    record("create-tag")
elif (method, endpoint) == ("POST", repository + "/releases"):
    assert fields == {"tag_name": tag, "name": tag, "draft": "true", "generate_release_notes": "true"}
    record("create-draft")
    print(json.dumps({"id": 42, "upload_url": upload_url + "{?name,label}"}))
elif (method, endpoint) == ("POST", upload_url):
    asset = Path(args[args.index("--input") + 1])
    assert asset.is_file() and fields == {"name": asset.name}
    assert "Content-Length: " + str(asset.stat().st_size) in args
    record("upload:" + asset.name)
elif (method, endpoint) == ("GET", draft):
    record("verify-draft")
    print(os.environ["RELEASE_JSON"])
elif (method, endpoint) == ("GET", repository + "/git/ref/tags/" + tag):
    assert args == ["--jq", '.object | select(.type == "commit") | .sha']
    record("verify-tag")
    print(os.environ["TAG_REVISION"])
elif (method, endpoint) == ("PATCH", draft):
    assert fields == {"draft": "false"}
    record("publish")
    print(os.environ["PUBLISHED_JSON"])
else:
    raise AssertionError((method, endpoint, args))
"""
            for name in ("gh", "git"):
                executable = directory / name
                executable.write_text(stub)
                executable.chmod(0o755)
            common_env = dict(os.environ, PATH=str(directory) + os.pathsep + os.environ["PATH"],
                              API_LOG=str(log), GITHUB_REPOSITORY="test/NetBlood", APPIMAGE_VERSION="1.0.0",
                              SOURCE_REVISION=revision, CHECKOUT_REVISION=revision, TAG_REVISION=revision,
                              GH_TOKEN="publication-token", PUBLISHED_JSON=json.dumps(published), FAIL_ACTION="")
            actions = ["create-tag", "create-draft", *(f"upload:{asset}" for asset in assets),
                       "verify-draft", "verify-tag", "publish"]
            for name, overrides, changes, last_action, expected in cases:
                with self.subTest(case=name):
                    log.write_text("")
                    env = dict(common_env, RELEASE_JSON=json.dumps(dict(release, **changes)))
                    env.update(overrides)
                    result = subprocess.run(["bash", "-eo", "pipefail", "-c", step["run"]], cwd=directory,
                                            env=env, text=True,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
                    self.assertEqual(result.returncode == 0, expected, result.stdout)
                    expected_actions = actions[:actions.index(last_action) + 1] if last_action else []
                    self.assertEqual(log.read_text().splitlines(), expected_actions, result.stdout)

    def test_strict_demo_result_parser(self):
        # A stub executable emits synthetic logs without reading the placeholders.
        with tempfile.TemporaryDirectory(prefix="netblood-demo-parser-") as directory:
            directory = Path(directory)
            assets = directory / "asset-placeholders"
            assets.mkdir()
            required = ["BLOOD.INI", "BLOOD.RFF", "GUI.RFF", "SOUNDS.RFF", "SURFACE.DAT", "VOXEL.DAT"]
            required += [f"TILES{i:03}.ART" for i in range(18)]
            for name in required:
                (assets / name).write_bytes(b"asset placeholder")
            archive = directory / "stub.pk3"
            archive.touch()
            cases = (
                ("complete", list(range(144)), 0, 0),
                ("excluded", list(range(143)), 1, 1),
                ("duplicate", [0] * 144, 0, 1),
                ("wrong-id", list(range(1, 145)), 0, 1),
            )
            for name, identifiers, skipped, expected in cases:
                with self.subTest(case=name):
                    binary = directory / name
                    log = "\n".join(f"Demo Synced: /validatedemos/TEST{i:03}.DEM" for i in identifiers)
                    log += f"\n1.21 Validation Successful! ({len(identifiers)} passed, {skipped} skipped)\n"
                    binary.write_text(f"#!{sys.executable}\nprint({log!r})\n")
                    binary.chmod(0o755)
                    result = subprocess.run(
                        [sys.executable, str(ROOT / "tests/demo-validation/run.py"), "--require-all",
                         "--binary", str(binary), "--data-dir", str(assets), "--archive", str(archive),
                         "--output-dir", str(directory / "evidence")],
                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30,
                    )
                    self.assertEqual(result.returncode, expected, result.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
