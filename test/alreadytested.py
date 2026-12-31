#!/usr/bin/env python3
"""Asks whether a pull request's run has tested the files of a commit that was pushed to master (#398).

    alreadytested.py    # in a job of the push; BEFORE is the commit that master was at until then

The push that merges a pull request would run the whole suite again, as a rule on the very files that the pull
request's run has just tested. In that case this names that run in GITHUB_OUTPUT, and CI leaves the repeat out.
All of this has to hold:

  - The commit is the merge of a pull request from a branch of this repository. Another repository's run may not
    add to the compiler cache (ccache.sh), so the push after it has to.
  - The branch ended with the same files, that is with the same Git tree.
  - The branch held all of master from before the push. A pull request's run tests the branch merged with master,
    and only then is that the branch itself.
  - All of the pull request's runs of this workflow at the end of the branch passed.

Otherwise everything runs, and so it does whenever GitHub gives no answer that can be read.
"""

import json
import os
import subprocess
import time

# Seconds before each question for the commit's pull request: GitHub may link the two a moment after the merge.
WAITS = [int(wait) for wait in os.environ.get("WAITS", "0 2 5 10").split()]


class Untested(Exception):
    """Why everything has to run."""


def ask(path):
    """What GitHub says about something in this repository."""
    command = ["gh", "api", f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"]
    answer = subprocess.run(command, capture_output=True, text=True, timeout=60)
    if answer.returncode:
        raise Untested(f"GitHub does not answer about {path}: {answer.stderr.strip()}")
    return json.loads(answer.stdout)


def merged(commit):
    """The pull request whose merge the commit is."""
    for wait in WAITS:
        time.sleep(wait)
        for pull in ask(f"commits/{commit}/pulls"):
            if pull["merged_at"] and pull["merge_commit_sha"] == commit:
                return pull
    raise Untested("the commit is not the merge of a pull request")


def files(commit):
    return ask(f"git/commits/{commit}")["tree"]["sha"]


def tested(commit, before, workflow):
    """The pull request that the commit merged, and its run that has tested the commit's files."""
    pull = merged(commit)
    name, head, source = f"pull request #{pull['number']}", pull["head"]["sha"], pull["head"]["repo"]
    if not source or source["full_name"] != os.environ["GITHUB_REPOSITORY"]:
        raise Untested(f"{name} comes from another repository")
    if files(commit) != files(head):
        raise Untested(f"{name} ended with other files")
    if ask(f"compare/{before}...{head}")["behind_by"] != 0:
        raise Untested(f"{name} lacked something that was on master before the merge")
    runs = ask(f"actions/workflows/{workflow}/runs?event=pull_request&head_sha={head}")["workflow_runs"]
    if not runs or any(run["conclusion"] != "success" for run in runs):
        raise Untested(f"{name} ended without a run that passed, or with one that did not")
    return name, runs[0]


def main():
    try:
        workflow = os.path.basename(os.environ["GITHUB_WORKFLOW_REF"].split("@")[0])
        name, run = tested(os.environ["GITHUB_SHA"], os.environ["BEFORE"], workflow)
    except Untested as why:
        print(f"Everything runs: {why}.")
    except Exception as why:  # an answer in another form, no gh: a question that failed must not fail the run
        print(f"Everything runs: {why!r}.")
    else:
        text = f"The run of {name} has tested these very files, so the other jobs are skipped: {run['html_url']}"
        print(text)
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
            print(text, file=summary)
        with open(os.environ["GITHUB_OUTPUT"], "a") as output:
            print(f"run={run['id']}", file=output)


main()
