# -*- coding: utf-8 -*-
"""sched 家族功能探针：CRUD/启停/复制/示例/预览/批量、shell 与 C 双执行器真跑、
运行日志、导入导出、调度线程自动触发（短间隔任务）。"""
import json
import os
import time

import smoke
from mainline_recovery_e2e import server, spare_port


def main():
    PORT = spare_port()
    target = smoke.fixture(PORT)
    shell = 'cmd' if os.name == 'nt' else 'sh'
    r = smoke.request
    with server(target, PORT):
        s, h, b = r(PORT, 'POST', '/admin/login', {'username': smoke.USER,
            'password': smoke.client_hash(smoke.USER, smoke.PASSWORD)})
        assert json.loads(b)['result'], b
        ck = h['Set-Cookie'].split(';')[0]

        # 视图页
        for p in ('/admin/view/sched', '/admin/view/sched/edit', '/admin/view/sched/dashboard', '/admin/view/sched/log'):
            assert r(PORT, 'GET', p, cookie=ck)[0] == 200, p

        # ---- CRUD：创建 shell 任务 ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-shell', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'once', 'onceAt': int(time.time() * 1000000) + 3600 * 1000000,
            'timeoutSec': 10, 'codeText': 'echo probe-shell-output\n'}, cookie=ck)
        ret = json.loads(b)
        assert ret['result'], b
        shell_id = ret['id']

        # 校验失败分支（缺代码）
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'bad', 'execType': 'shell', 'scheduleType': 'once',
            'onceAt': 1, 'codeText': ''}, cookie=ck)
        assert not json.loads(b)['result'], b

        # 详情 / 预览
        s, _, b = r(PORT, 'GET', '/admin/sched/task?id=%d' % shell_id, cookie=ck)
        assert json.loads(b)['result'] and json.loads(b)['data']['name'] == 'probe-shell', b
        s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
            'scheduleType': 'cron', 'cronExpr': '0 */5 * * * *',
            'execType': 'shell', 'codeText': 'x', 'name': 'p'}, cookie=ck)
        preview = json.loads(b)
        assert preview['result'] and len(preview['data']) == 5, b
        # 预览间隔
        s, _, b = r(PORT, 'POST', '/admin/sched/preview', {
            'scheduleType': 'interval', 'intervalValue': 30, 'intervalUnit': 'second',
            'execType': 'shell', 'codeText': 'x', 'name': 'p'}, cookie=ck)
        preview = json.loads(b)
        ats = [x['at'] for x in preview['data']]
        assert all(abs(ats[i+1] - ats[i] - 30000000) <= 2 for i in range(4)), ats

        # 更新
        s, _, b = r(PORT, 'PUT', '/admin/sched/task/save', {
            'id': shell_id, 'name': 'probe-shell-2', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'once', 'onceAt': int(time.time() * 1000000) + 7200 * 1000000,
            'timeoutSec': 10, 'codeText': 'echo updated\n'}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'GET', '/admin/sched/tasks?page=1&limit=10&search=probe-shell-2', cookie=ck)
        assert json.loads(b)['count'] == 1, b

        # ---- 立即运行 shell 任务 → 运行日志出现 success ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/run?id=%d' % shell_id, cookie=ck)
        assert json.loads(b)['result'], b
        ok = False
        for _ in range(30):
            time.sleep(0.4)
            s, _, b = r(PORT, 'GET', '/admin/sched/logs?page=1&limit=5&taskId=%d' % shell_id, cookie=ck)
            rows = json.loads(b)['data']
            if rows and rows[0]['status'] in ('success', 'failed'):
                assert rows[0]['status'] == 'success', rows[0]
                assert rows[0]['triggerSource'] == 'manual'
                ok = True
                break
        assert ok, 'shell run log missing'

        # ---- C 任务真跑（生成 runner → 独立 XS 子进程） ----
        cached = target / 'data/sched/cache/value_util.h'
        stale = b'#error obsolete cached SDK\n'
        cached.write_bytes(stale)
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-c', 'execType': 'c', 'scheduleType': 'once', 'customText': '{"value":42}',
            'onceAt': int(time.time() * 1000000) + 3600 * 1000000, 'timeoutSec': 30,
            'codeText': 'int TaskProc(TaskInfo* info) {\n'
                        '    if (ValueInt(info->custom_data, "value") != 42) return 1;\n'
                        '    snprintf(info->output, SCHED_OUTPUT_CAP, "c-task-%lld", (long long)info->task_id);\n'
                        '    return 0;\n'
                        '}\n'}, cookie=ck)
        ret = json.loads(b)
        assert ret['result'], b
        c_id = ret['id']
        s, _, b = r(PORT, 'POST', '/admin/sched/task/run?id=%d' % c_id, cookie=ck)
        assert json.loads(b)['result'], b
        for _ in range(60):
            time.sleep(0.5)
            _, _, b = r(PORT, 'GET', f'/admin/sched/logs/export?taskId={c_id}', cookie=ck)
            rows = json.loads(b)
            if rows and rows[0]['status'] != 'running':
                assert rows[0]['status'] == 'success' and f'c-task-{c_id}' in rows[0]['stdout'], rows[0]
                break
        else:
            raise AssertionError('C task did not finish')
        assert cached.read_bytes() == stale
        assert not list(cached.parent.glob(f'task_{c_id}_*'))

        # ---- 复制 / 示例 / 批量 ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/copy?id=%d' % shell_id, cookie=ck)
        assert json.loads(b)['result'], b
        copy_id = json.loads(b)['id']
        s, _, b = r(PORT, 'POST', '/admin/sched/task/example?kind=c', cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'POST', '/admin/sched/task/batch_enable', {'ids': [shell_id, c_id], 'op': 'enable'}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'POST', '/admin/sched/task/batch_delete', {'ids': [copy_id], 'op': 'delete'}, cookie=ck)
        assert json.loads(b)['result'], b

        # ---- 调度线程自动触发（3 秒间隔任务，等 8 秒） ----
        s, _, b = r(PORT, 'POST', '/admin/sched/task/save', {
            'name': 'probe-auto', 'execType': 'shell', 'shellType': shell,
            'scheduleType': 'interval', 'intervalValue': 3, 'intervalUnit': 'second',
            'timeoutSec': 10, 'codeText': 'echo auto\n'}, cookie=ck)
        auto_id = json.loads(b)['id']
        s, _, b = r(PORT, 'POST', '/admin/sched/task/enable?id=%d&enabled=1' % auto_id, cookie=ck)
        assert json.loads(b)['result'], b
        time.sleep(8)
        s, _, b = r(PORT, 'GET', '/admin/sched/logs?page=1&limit=10&taskId=%d' % auto_id, cookie=ck)
        runs = json.loads(b)['data']
        assert len(runs) >= 2 and all(x['status'] in ('success', 'running') for x in runs), \
            [x['status'] for x in runs]
        assert all(x['triggerSource'] == 'scheduler' for x in runs), runs[0]

        # ---- 仪表盘 / 导出 / 导入 / 日志清空 ----
        s, _, b = r(PORT, 'GET', '/admin/sched/dashboard', cookie=ck)
        dash = json.loads(b)
        assert dash['result'] and dash['data']['total'] >= 3, b
        s, _, b = r(PORT, 'GET', '/admin/sched/export', cookie=ck)
        exported = json.loads(b)
        assert isinstance(exported, list) and any(t['name'] == 'probe-auto' for t in exported), b[:200]
        # 导入（改名后）
        payload = [dict(t) for t in exported if t['name'] == 'probe-auto']
        payload[0]['name'] = 'probe-imported'
        s, _, b = r(PORT, 'POST', '/admin/sched/import', payload, cookie=ck)
        assert json.loads(b)['result'], b
        # 重复导入同名 → skip
        s, _, b = r(PORT, 'POST', '/admin/sched/import', payload, cookie=ck)
        assert '跳过 1' in json.loads(b)['message'], b
        s, _, b = r(PORT, 'POST', '/admin/sched/logs/clear', {}, cookie=ck)
        assert json.loads(b)['result'], b
        s, _, b = r(PORT, 'GET', '/admin/sched/logs?page=1&limit=10', cookie=ck)
        assert json.loads(b)['count'] == 0, b

        # 停用自动任务，避免 teardown 竞态
        r(PORT, 'POST', '/admin/sched/task/enable?id=%d&enabled=0' % auto_id, cookie=ck)
        print('SCHED PROBE PASS')

if __name__ == '__main__':
    main()
