"""Check historical timestamps and monotonic budgets with the actual xs SDK."""
import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <xsbase.h>
#include <stdio.h>
#include <stdlib.h>
#include "xadmin_time.h"
#include "xadmin_util.h"
/* 模拟本地时钟从 02:00 或 01:30 回拨至 01:00，不修改宿主时区。 */
static xtime rollback;
static int shift, conversions;
static bool testLocal(xtime t, xdatetime* d) {
    if (!shift) return xrtTimeLocal(t, d);
    int offset = t < rollback ? shift : 0;
    if (!xrtTimeSplit(t + offset * 1000, d)) return false;
    d->Offset = offset;
    return true;
}
static bool testFromLocal(const xdatetime* d, xtimefold fold, xtime* t) {
    if (!shift) return xrtTimeFromLocal(d, fold, t);
    conversions++;
    if (fold != XTIME_FOLD_EARLIER || !xrtTimeMake(d, t)) return false;
    if (*t < rollback + shift * 1000) *t -= shift * 1000;
    return true;
}
#define xrtTimeLocal testLocal
#define xrtTimeFromLocal testFromLocal
/* CRON_SOURCE */
#undef xrtTimeLocal
#undef xrtTimeFromLocal
void ServiceInit(XS_HostInfo* host) {
    xtime epoch, earlier, historic;
    xdatetime date;
    if (!XAdmin_TimeFromUnixUs(0, &epoch) || epoch != XRT_TIME_UNIX_EPOCH ||
        !XAdmin_TimeFromUnixUs(-1, &earlier) || earlier != epoch - 1 ||
        !XAdmin_TimeFromUnixUs(1767225600000000LL, &historic) ||
        !xrtTimeSplit(historic, &date) || date.Year != 2026 || date.Month != 1 || date.Day != 1)
        {printf("time conversion failed: %lld %lld %lld %lld/%d/%d\n",(long long)epoch,(long long)earlier,(long long)historic,(long long)date.Year,date.Month,date.Day);exit(2);}
    xtime now = xrtNow();
    int64 unixMs;
    if (!xrtTimeToUnixMs(now, &unixMs) || now - unixMs != epoch ||
        XAdmin_UnixUsFromTime(now) != unixMs * 1000) {
        printf("time unit conversion failed\n");exit(2);
    }
    char* marker = xrtPathJoin(host->Path, "clock.txt");
    xfileinfo file = {0};
    bool fileTimeOk = marker && xrtPathStat(marker, false, &file) &&
        XAdmin_UnixUsFromTime(file.Modified) == 1767225600123000LL;
    xrtFree(marker);
    if (!fileTimeOk) {printf("file time conversion failed\n");exit(2);}
    xdatetime local = {0}; xtime after, expected;
    local.Year=2026; local.Month=1; local.Day=1; local.Hour=8;
    if (!xrtTimeFromLocal(&local,XTIME_FOLD_EARLIER,&after)) {printf("local conversion failed\n");exit(4);}
    local.Minute=30;
    if (!xrtTimeFromLocal(&local,XTIME_FOLD_EARLIER,&expected) ||
        Sched_CalcCronNextTime("0 30 8 * * * *",xrtTimeUnix(after)*1000000)!=xrtTimeUnix(expected)*1000000 ||
        Sched_CalcCronNextTime("* * * * * * *",xrtTimeUnix(after)*1000000+500000)!=xrtTimeUnix(after)*1000000+1000000) {
        printf("cron failed: %lld %lld %lld %lld\n",(long long)xrtTimeUnix(after),(long long)xrtTimeUnix(expected),(long long)Sched_CalcCronNextTime("0 30 8 * * * *",xrtTimeUnix(after)*1000000),(long long)Sched_CalcCronNextTime("* * * * * * *",xrtTimeUnix(after)*1000000+500000));exit(4);}
    local.Hour=1; local.Minute=0;
    if (!xrtTimeMake(&local, &rollback)) exit(4);
    int64 base=xrtTimeUnix(rollback)*1000000;
    for (shift=1800; shift<=3600; shift+=1800) {
        conversions=0;
        if (Sched_CalcCronNextTime("* * * * * *",base-1)!=base+(int64)shift*1000000 || conversions>2 ||
            Sched_CalcCronNextTime("0 15 1 * * *",base)!=base+87300000000LL ||
            Sched_CalcCronNextTime("0 45 1 * * *",base)!=base+(shift==1800 ? 2700000000LL : 89100000000LL))
            {printf("cron rollback failed: %d seconds\n",shift);exit(4);}
    }
    XAdminDeadline deadline = XAdmin_DeadlineAfterMs(80);
    int64 before = XAdmin_DeadlineRemainingMs(deadline);
    xrtSleep(110);
    if (before <= 0 || before > 81 || !XAdmin_DeadlineExpired(deadline)) {printf("deadline failed: %lld %lld\n",(long long)before,(long long)XAdmin_DeadlineRemainingMs(deadline));exit(3);}
    printf("TIME_CONTRACT {\"xrt_ms\":%lld,\"unix_ms\":%lld,\"now_us\":%lld,\"budget_ms\":%lld}\n",
        (long long)now, (long long)unixMs, (long long)XAdmin_UnixUsFromTime(now), (long long)before);
    exit(0);
}
'''

def run(exe):
    base = Path(os.environ.get('XADMIN_TEST_RUNTIME_ROOT') or ROOT / 'tests/.runtime').resolve()
    base.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='time-contract-', dir=base) as name:
        site = Path(name)
        shutil.copyfile(ROOT / 'include/xadmin/time.h', site / 'xadmin_time.h')
        shutil.copyfile(ROOT / 'modules/util.h', site / 'xadmin_util.h')
        module=(ROOT/'modules/sched.h').read_text(encoding='utf-8')
        prefix=module[module.index('#define SCHED_YEAR_BASE'):module.index('typedef struct SchedTaskSnapshot')]
        cron=module[module.index('/* ---- cron 解析'):module.index('/* ---- 下一跳计算')]
        (site / 'main.c').write_text(SOURCE.replace('/* CRON_SOURCE */',prefix+cron), encoding='utf-8')
        (site / 'wwwroot').mkdir()
        marker = site / 'wwwroot/clock.txt'
        marker.write_text('time contract', encoding='utf-8')
        os.utime(marker, ns=(1767225600123000000, 1767225600123000000))
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0)); port = sock.getsockname()[1]
        config = {'services':[{'name':'time-contract','enabled':True,'class':'http','ip':'127.0.0.1','port':port,
            'host_default':{'name':'time-contract','enabled':True,'path':str(site/'wwwroot'),
                            'devlang':'c','devfile':str(site/'main.c')}}]}
        (site / 'xs.json').write_text(json.dumps(config))
        begin = time.time()
        proc = subprocess.run([str(exe.resolve()),str(site/'xs.json')],cwd=ROOT,
            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=20,
            creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0))
        output = proc.stdout.decode(errors='replace')
        assert proc.returncode == 0, (proc.returncode,output)
        row = next(line for line in output.splitlines() if line.startswith('TIME_CONTRACT '))
        result = json.loads(row[len('TIME_CONTRACT '):])
        assert begin - 1 <= result['now_us'] / 1_000_000 <= time.time() + 1, result
        assert result['xrt_ms'] - result['unix_ms'] == 62135596800000
        assert result['unix_ms'] * 1000 == result['now_us']
        print('PASS Gregorian milliseconds for clock and file metadata, Unix epoch conversion, local cron and 80 ms budget')

if __name__ == '__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--exe',type=Path,required=True)
    run(parser.parse_args().exe)
