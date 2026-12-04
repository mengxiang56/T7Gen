"""Check the final result of the H240 routed and filled single-core-voltage fixture."""
import argparse
import json
import re
from pathlib import Path

VOLTAGE_NOTICE = 'IO_CONNECT_CORE_NET_VOLTAGE_IS_CORE:WARNING'


def routing_result(work):
    log = (work / 'fixture/fixture.log').read_text()
    counts = re.findall(r'#Total number of DRC violations =\s*(\d+)', log)
    if not counts:
        raise ValueError('detailed router DRC count missing')
    connected = 'Found no problems or warnings.' in (work / 'fixture/connectivity.rpt').read_text()
    return dict(connected=connected, router_drc=int(counts[-1]))


def check(work):
    def invocation(path):
        return json.loads((work / path / 'invocation.json').read_text())

    lvs = invocation('reports/lvs')
    drc = invocation('filled-reports/context')
    if lvs['status'] not in ('correct', 'incorrect') or (lvs['returncode'] and lvs['status'] == 'correct'):
        raise ValueError('single-cell LVS did not complete correctly')
    if drc['returncode'] or drc['status'] not in ('markers', 'clean') or drc['top'] != 'MGEN_CONTEXT':
        raise ValueError('filled-array DRC did not complete correctly')
    report = (work / 'filled-reports/context/DRC.rep').read_text()
    rules = re.findall(r'^RULECHECK (\S+)\s+\.+\s+TOTAL Result Count =\s*(\d+)\s+\((\d+)\)', report, re.M)
    executed = re.search(r'TOTAL DRC RuleChecks Executed:\s*(\d+)', report)
    if not executed or not rules or len(rules) != int(executed[1]):
        raise ValueError('incomplete DRC rule summary')
    if sum(int(n) for _, n, _ in rules) != drc['results'] or sum(int(n) for _, _, n in rules) != drc['expanded_results']:
        raise ValueError('DRC totals disagree with rule summary')
    violations = {name: int(n) for name, n, _ in rules if int(n) and name != VOLTAGE_NOTICE}
    notices = sum(int(n) for name, n, _ in rules if name == VOLTAGE_NOTICE)
    route = routing_result(work)
    return dict(lvs=lvs['status'], **route, checks=int(executed[1]),
                filled_raw=drc['results'], core_voltage_notices=notices, violations=violations,
                passed=lvs['status'] == 'correct' and route['connected'] and route['router_drc'] == 0 and not violations)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('work', type=Path)
    parser.add_argument('--routing-only', action='store_true', help='reject incomplete connections or router DRC before fill')
    args = parser.parse_args()
    try:
        if args.routing_only:
            result = routing_result(args.work)
            result['stage'] = 'detailed-routing'
            result['routing_passed'] = result['connected'] and result['router_drc'] == 0
        else:
            result = check(args.work)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"Incomplete physical verification: {error}\n")
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result.get('routing_passed', result.get('passed')) else 1)
