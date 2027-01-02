#!/usr/bin/env python3
"""The built programs and the app a run makes are not left for anyone to download: ci.yml, drop-artifacts.sh and
rerun-unacquired.yml, with a stand-in for `gh`.

    python3 tools/ci/test_artifacts.py"""
import json, os, re, subprocess, tempfile, textwrap, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(name):
    with open(ROOT + "/" + name) as f:
        return f.read()


def job(name):
    return re.search(r"^  %s:\n(.*?)(?=^  [a-z][\w-]*:\n|\Z)" % name, read(".github/workflows/ci.yml"), re.M | re.S).group(1)


def steps(name):
    return re.split(r"^      - ", job(name), flags=re.M)[1:]


def upload(jobname, artifact):
    return [s for s in steps(jobname) if "upload-artifact" in s and re.search(r"name: %s\n" % artifact, s)]


FAKE = r"""#!/usr/bin/env python3
import json, os, subprocess, sys
here = os.environ["FAKE"]
args = sys.argv[1:]
def log(line):
    with open(here + "/log", "a") as f: f.write(line + "\n")
if args[0] == "run": log("rerun " + args[2]); sys.exit(0)
url = next(a for a in args if a.startswith("repos/"))
if "DELETE" in args:
    log("delete " + url.rsplit("/", 1)[1]); sys.exit(1 if os.path.exists(here + "/refuse") else 0)
data = json.load(open(here + "/data.json"))
key = "artifacts" if "/artifacts" in url else "annotations" if "/annotations" in url else "newest" if "workflows/ci.yml" in url \
    else "jobs" if "/jobs" in url else "run"
out = subprocess.run(["jq", "-r", args[args.index("--jq") + 1]], input=json.dumps(data[key]), text=True, stdout=subprocess.PIPE, check=True)
sys.stdout.write(out.stdout)
"""

ARTIFACTS = {"artifacts": [{"id": i, "name": n} for i, n in ((1, "app-unsigned"), (2, "bin-release"), (3, "build-logs"), (4, "test-support-release"))]}


class Run(unittest.TestCase):
    def run_with(self, script, jobs=(), refuse=False, newest=7, **env):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        os.makedirs(tmp.name + "/bin")
        with open(tmp.name + "/bin/gh", "w") as f:
            f.write(FAKE)
        os.chmod(tmp.name + "/bin/gh", 0o755)
        data = {"artifacts": ARTIFACTS, "run": {"run_attempt": 1}, "newest": {"workflow_runs": [{"id": newest, "event": "push"}]},
                "jobs": {"jobs": [{"id": i, "conclusion": c, "steps": [{}] * n} for i, (c, n) in enumerate(jobs)]},
                "annotations": [{"message": "The job was not acquired by Runner of type hosted"}]}
        with open(tmp.name + "/data.json", "w") as f:
            json.dump(data, f)
        if refuse:
            open(tmp.name + "/refuse", "w").close()
        environment = dict(os.environ, PATH=tmp.name + "/bin:" + os.environ["PATH"], FAKE=tmp.name, REPO="o/r", RUN_ID="7",
                           GITHUB_STEP_SUMMARY=tmp.name + "/summary", **env)
        done = subprocess.run(["bash", "-c", script], cwd=ROOT, env=environment, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        log = open(tmp.name + "/log").read().split("\n")[:-1] if os.path.exists(tmp.name + "/log") else []
        return done.returncode, log


class Workflow(unittest.TestCase):
    def test_the_signed_app_is_kept_only_for_a_publish(self):
        switches = "(vars.PUBLISH_UPDATES == 'true' || vars.PUBLISH_PREVIEW == 'true')"
        self.assertIn(switches, re.search(r"^    if: (.*)$", job("publish"), re.M).group(1))
        (step,) = upload("sign", "app-signed")
        self.assertIn("if: steps.secrets.outputs.present == 'true' && " + switches, step)

    def test_the_report_takes_the_programs_off_every_run(self):
        self.assertIn("if: always()", job("report"))
        self.assertIn("actions: write", job("report"))
        (step,) = [s for s in steps("report") if "tools/ci/drop-artifacts.sh" in s]
        self.assertIn("if: always()", step)
        for name in ("cpu-tests", "gpu-hosted", "cpu-assets", "app-floor", "sign"):
            self.assertRegex(job("report"), r"needs: \[[^\]]*\b%s\b" % name)


class Drop(Run):
    def drop(self, event="push", attempt="1", **kw):
        return self.run_with("tools/ci/drop-artifacts.sh", EVENT=event, ATTEMPT=attempt, **kw)

    GONE = ["delete 1", "delete 2"]

    def test_a_run_that_passed(self):
        self.assertEqual(self.drop(jobs=[("success", 5)]), (0, self.GONE))

    def test_a_run_with_a_real_failure(self):
        self.assertEqual(self.drop(jobs=[("failure", 5), ("failure", 0)]), (0, self.GONE))

    def test_kept_while_it_may_be_rerun_for_want_of_a_runner(self):
        self.assertEqual(self.drop(jobs=[("success", 5), ("cancelled", 0)]), (0, []))

    def test_not_kept_when_no_rerun_can_follow(self):
        jobs = [("cancelled", 0)]
        self.assertEqual(self.drop(jobs=jobs, attempt="4"), (0, self.GONE))
        self.assertEqual(self.drop(jobs=jobs, event="workflow_dispatch"), (0, self.GONE))

    def test_a_refused_delete_is_not_silent(self):
        self.assertNotEqual(self.drop(jobs=[("success", 5)], refuse=True)[0], 0)


class Rerun(Run):
    def rerun(self, **kw):
        block = read(".github/workflows/rerun-unacquired.yml").split("run: |\n", 1)[1]
        return self.run_with(textwrap.dedent(block), ATTEMPT="1", BRANCH="main", WAIT_SECONDS="0", **kw)

    def test_a_rerun_keeps_them(self):
        self.assertEqual(self.rerun(jobs=[("cancelled", 0)]), (0, ["rerun 7"]))

    def test_no_rerun_takes_them_off(self):
        gone = (0, ["delete 1", "delete 2"])
        self.assertEqual(self.rerun(jobs=[("cancelled", 0)], newest=8), gone)
        self.assertEqual(self.rerun(jobs=[("failure", 3)]), gone)


if __name__ == "__main__":
    unittest.main()
