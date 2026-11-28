"""Measure only a proved final premap using the pinned archive's DC configuration."""
import fcntl
import re
from time import monotonic, sleep

from common import DATABASE, DC, FOLLOWUP, TCL, sha, timed, load, write

PROTECTED_TCL = FOLLOWUP / "08_wide_multiplier_stages/arms/case_0470/dc_map_protected.tcl"
AREA = re.compile(r"^Combinational area:\s+([0-9.eE+-]+)\s*$", re.M)
COMPILE = re.compile(r"^DC_MAPPING_SECONDS ([0-9.]+)$", re.M)
VERSION = re.compile(r"^\s*(Version [^\n]+)", re.M)
POST_FAX = re.compile(r"^FAX_PROTECT_POST_COMPILE target=(\d+) protected=(\d+) same_names=(\d+)$", re.M)
LICENSE_BUSY = "licenses are in use. (SEC-50)"


def comb_area(report):
    return AREA.search(report.read_text())[1]


def verify_dc_artifacts(out, log, protected_list):
    text = log.read_text(errors="replace")
    assert "\nDC_MAP_ONLY=true\n" in text and "\nDC_BACKEND_COMPLETE\n" in text, log
    mapped = out / "dc_mapped.v"
    report = out / "dc_area.rpt"
    assert mapped.stat().st_size > 0
    result = {"CombArea": comb_area(report), "dc_compile_s": float(COMPILE.search(text)[1]),
              "dc_version": VERSION.search(text)[1].strip(), "dc_log": str(log),
              "dc_area_report": str(report), "dc_area_report_sha256": sha(report),
              "mapped": str(mapped), "mapped_sha256": sha(mapped)}
    if protected_list is not None:
        match = POST_FAX.search(text)
        count = len(protected_list.read_text().splitlines())
        assert match and int(match[2]) == count and match[3] == "1", log
        retained = out / "fax_post_compile_names.txt"
        assert sha(retained) == sha(protected_list), retained
        result.update(protected_fax=int(match[2]), mapped_fax=int(match[1]),
                      retained_fax_names_sha256=sha(retained))
    return result


def map_once(case, source, certificate, cpus, env, out, manifest, fax=None):
    """A receipt lock permits multiple license attempts and one started mapping."""
    run_tcl = TCL if fax is None else PROTECTED_TCL
    prem_sha = sha(source)
    fax_sha = sha(fax) if fax is not None else None
    if fax is not None:
        expected = load(PROTECTED_TCL.with_name("protection_input.json"))["protected_tcl_sha256"]
        assert sha(run_tcl) == expected
    else:
        assert sha(run_tcl) == manifest["tool_sha256"]["dc_map.tcl"]
    identity = {
        "case": case, "premap": str(source), "premap_sha256": prem_sha,
        "certificate_sha256": sha(certificate), "certificate": str(certificate),
        "tool_sha256": {name: manifest["tool_sha256"][name] for name in ("dc_shell", "gscl45nm.db")},
        "tcl": str(run_tcl), "tcl_sha256": sha(run_tcl), "fax_sha256": fax_sha,
    }
    out.mkdir(parents=True, exist_ok=True)
    with (out / "dc.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        receipt = out / "mapping.json"
        if receipt.is_file():
            previous = load(receipt)
            assert previous["identity"] == identity, receipt
            return previous
        database = out.parent / DATABASE.name
        if not database.exists():
            database.symlink_to(DATABASE)
        assert database.resolve() == DATABASE
        premap = out / "premap.v"
        if not premap.exists():
            premap.symlink_to(source)
        assert sha(premap) == prem_sha
        if fax is not None:
            link = out / "fax_instances.txt"
            if not link.exists():
                link.symlink_to(fax)
            assert sha(link) == fax_sha
        start = monotonic()
        previous = sorted(out.glob("dc_attempt_*.log"))
        assert all(LICENSE_BUSY in log.read_text(errors="replace") and
                   "\nDC_MAP_ONLY=true\n" not in log.read_text(errors="replace")
                   for log in previous), (
            "An existing attempt reached execution. Recover the exact mapping receipt from its logs.",
            out,
        )
        attempt = len(previous)
        while True:
            attempt += 1
            stem = f"dc_attempt_{attempt:04d}"
            execution = timed(stem, ["/bin/bash", DC, "-f", run_tcl], out, cpus, env)
            log = out / f"{stem}.log"
            text = log.read_text(errors="replace")
            if not (execution["exit"] and LICENSE_BUSY in text and "\nDC_MAP_ONLY=true\n" not in text):
                break
            if attempt == 1:
                print("dc_license_wait", case, "SEC-50", flush=True)
            sleep(12 + int(case[-2:]) % 9)
        evidence = {
            "identity": identity, "origin": "new_dc", "physical_cpus": cpus, "license_retries": attempt - 1,
            "total_wall_s": monotonic() - start, **execution,
        }
        if execution["exit"]:
            evidence.update(status="mapping_failed", dc_log=str(log))
        else:
            assert sha(premap) == prem_sha
            evidence.update(status="mapped", **verify_dc_artifacts(out, log, fax))
        write(receipt, evidence)
        return evidence
