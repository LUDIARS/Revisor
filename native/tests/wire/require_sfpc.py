"""Print the required Linux CTest cases and fail on missing, skipped or incomplete results."""
import sys
from xml.etree import ElementTree

required = {
    "service_link_config": [],
    "merge_chains": [],
    "plan_executor": ["independent nodes overlap in time"],
    "plan_scheduler": ["maxParallel bounds what runs at once"],
    "test_units": ["timing is absent for another head"],
    "service_link": ["request expired code=", "request wrong-generation code=", "request wrong-key code=",
                     "request wrong-audience code=", "request wrong-caller code=", "fixture read:"],
    "state_feed": [],
    "org_separation": ["org-a worker reads", "org-a control submits", "org-b same issuer unpaired: no way in",
                       "org-b worker paired by mistake: no way in", "org-b control paired by mistake: refused",
                       "control case, org-b worker named here: reads"],
    "link_host": [],
    "review_chain": ["fixture progress: checks/tests="],
    "review_chains": [],
    "review_orders": ["ReadChain after restart:", "ReadChain fixture valid", "ReadChain fixture wrong-requestId",
                      "ReadChain fixture wrong-chain", "ReadChain fixture wrong-call", "ReadChain timing fixture", "ReadChain worker fixture"],
    "concordia_notices": [],
    "sfpc_v4": ["PASS " + case for case in (
        "request ALPN v4 ServerHello", "request ALPN v3 refused", "request worker wait", "request rejected worker review",
        "request rejected unauthorized wait", "request rejected invalid read", "request rejected missing review",
        "request rejected invalid submit", "response submit conflict", "response replay same submission",
        "request rejected worker evidence", "response review blocked", "response status without report body", "response evidence", "response state change")],
}
cases = ElementTree.parse(sys.argv[1]).findall("testcase")
for suffix, markers in required.items():
    name = "revisor.native." + suffix
    matches = [case for case in cases if case.get("name") == name]
    if len(matches) != 1:
        sys.exit("missing or duplicate test: " + name)
    case = matches[0]
    log = case.findtext("system-out", "")
    print(name, log, sep="\n")
    if case.get("status") != "run" or any(case.find(tag) is not None for tag in ("failure", "error", "skipped")):
        sys.exit("not passed: " + name)
    if suffix != "sfpc_v4" and ("ok - " not in log or " fail 0" not in log):
        sys.exit("no successful native test summary: " + name)
    if "FAIL" in log or "not ok - " in log or any(marker not in log for marker in markers):
        sys.exit("failed or incomplete evidence: " + name)
