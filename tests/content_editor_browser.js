const { chromium } = require('playwright');
const assert = require('node:assert/strict');
const [port, [name, value], password] = JSON.parse(require('node:fs').readFileSync(0, 'utf8'));
const url = 'http://127.0.0.1:' + port;

(async () => {
    const browser = await chromium.launch({
        executablePath: process.env.CHROME_PATH || 'C:/Program Files/Google/Chrome/Application/chrome.exe',
        headless: true
    });
    try {
        const ctx = await browser.newContext({viewport: {width: 1450, height: 940}});
        await ctx.addCookies([{name, value, url}]);
        const page = await ctx.newPage();
        page.setDefaultTimeout(12000);
        const errors = [];
        page.on('pageerror', e => {errors.push(e.message); console.error(e.message);});
        page.on('dialog', d => {if (d.type() === 'confirm' && (d.message().includes('确认保存并生成') || d.message().startsWith('确认登记 qa.note '))) return d.accept(); errors.push(d.message()); console.error(d.message()); d.dismiss();});
        async function post(path, data, headers = {}) {
            const reply = await ctx.request.post(url + path, {data, headers});
            const body = await reply.json();
            assert.ok(reply.ok() && body.result !== false, path + ': ' + body.message);
            return body;
        }
        const schedPath = '/admin/sched/task';
        const job = {name:'edit-check', enabled:false, scheduleType:'once', onceAt:2051222423123456,
            codeText:'# disabled', retryCount:3, retryDelaySec:0, intervalValue:0};
        const jobId = (await post(schedPath + '/save', job)).id;
        await page.goto(url + '/admin/view/sched/edit?id=' + jobId);
        await page.waitForFunction(() => document.querySelector('[name=name]').value === 'edit-check');
        await page.fill('[name=name]', 'renamed');
        const jobSaved = page.waitForResponse(r => r.url().endsWith(schedPath + '/save'));
        assert.ok(await page.locator('#btn_sched_save').evaluate(button => {
            button.click();
            button.click();
            return button.disabled;
        }));
        assert.ok((await (await jobSaved).json()).result);
        const updated = (await (await ctx.request.get(url + schedPath + '?id=' + jobId)).json()).data;
        assert.equal(updated.name, 'renamed');
        assert.equal(updated.enabled, false);
        assert.equal(updated.retryDelaySec, 0);
        assert.equal(updated.intervalValue, 0);
        assert.equal(updated.onceAt, job.onceAt);
        const xid = 'qa.readers';
        const admin = '/admin/api/plugin/' + xid;
        await post('/admin/content/save', {xid, title:'读者专栏', fields:[{name:'title', type:'text'}],
            capabilities:[{key:'content.access'}]});
        await post('/admin/content/generate', {xid});
        await post('/admin/plugin/enable', {name:xid});
        await post(admin + '/save', {data:{title:'Visible & <plain>'}});
        const paidId = (await post(admin + '/save', {data:{title:'Paid article'}})).id;
        await post(admin + '/access/rule/save', {contentId:paidId, accessMode:'paid', status:1, price:75});
        await page.goto(url + '/admin');
        const models = page.getByText('模型管理', {exact:true}).first();
        await models.waitFor({state:'attached'});
        if (!await models.isVisible()) await page.getByText('内容管理', {exact:true}).first().click();
        await models.click();
        const modified = page.locator('.layui-table-main tr').filter({hasText:xid}).locator('[data-field="updateTime"]');
        const info = await (await ctx.request.get(url + '/admin/content/type?xid=' + xid)).json();
        assert.ok(info.data.updateTime);
        assert.equal((await modified.innerText()).trim(), info.data.updateTime);
        // Finding the model generation route must work from later pages of the API list.
        const routes = page.locator('a[menu-url="/admin/view/auth/uris"]').first();
        if (!await routes.isVisible()) await page.getByText('设置', {exact:true}).first().click();
        await routes.click();
        const list = page.locator('[lay-table-id="Table_Auth_URIs"]');
        await list.locator('.layui-laypage-next').click();
        await list.locator('.layui-laypage-curr').getByText('2', {exact:true}).waitFor();
        await list.locator('#searchUris').fill('/admin/content/generate');
        const filtered = page.waitForResponse(r => r.url().includes('/admin/auth/uris?') && r.url().includes('search='));
        await list.locator('[lay-event="Auth_URIs_Search"]').click();
        assert.equal(new URL((await filtered).url()).searchParams.get('page'), '1');
        await list.locator('tbody').getByText('/admin/content/generate', {exact:true}).waitFor();
        const allRoutes = page.waitForResponse(r => r.url().includes('/admin/auth/uris?') && r.url().includes('plugin=__all__'));
        await list.locator('#Search_URIs_Plugin').selectOption('__all__', {force:true});
        assert.equal((await (await allRoutes).json()).count, 1);
        const editorId = 'qa.settings';
        await post('/admin/content/save', {xid:editorId, title:'Settings', fields:[{name:'title', type:'text'}],
            capabilities:[{key:'content.tag', config:{maxDetailTags:5, extra:'keep'}},
                          {key:'content.sensitive', config:{fields:['title','summary']}}]});
        await page.goto(url + '/admin/view/content/editor?xid=' + editorId);
        await page.waitForFunction(() => contentState.capabilityConfig['content.tag'] && contentState.capabilities.length);
        await page.click('[data-tab=capabilities]');
        await page.click('#side_capabilities [data-cap="content.tag"]');
        const limit = page.locator('#cap_form_host [name=maxDetailTags]');
        await limit.fill('6');
        await limit.blur();
        await page.click('#side_capabilities [data-cap="content.sensitive"]');
        const scan = page.locator('#cap_form_host [name=fields]');
        await scan.first().waitFor();
        assert.deepEqual(await scan.evaluateAll(items => items.filter(el => el.checked).map(el => el.value)), ['title','summary']);
        await scan.first().uncheck();
        const settings = await page.evaluate(() => buildSpec());
        assert.deepEqual(settings.capabilities.find(c => c.key === 'content.sensitive').config.fields, ['summary']);
        assert.deepEqual(settings.capabilities.find(c => c.key === 'content.tag').config, {maxDetailTags:6, extra:'keep'});
        await post('/admin/content/save', settings);
        await post('/admin/content/generate', {xid:editorId});
        await page.goto(url + '/admin/view/content/editor');
        for (const [preset, xid] of [['downloads-v1','site.downloads'], ['blog-v1','site.blog']]) {
            await page.selectOption('#content_preset', preset);
            await page.click('#content_template');
            assert.equal(await page.inputValue('[lay-filter=content_model_form] [name=xid]'), xid);
            assert.match(await page.innerText('#content_state'), /已载入/);
        }
        await page.click('[data-tab=fields]');
        await page.fill('[lay-filter=content_field_form] [name=title]', '新标题');
        await page.click('#side_fields [data-index="1"]');
        await page.click('[data-tab=pages]');
        await page.selectOption('#page_theme', 'ink');
        await page.selectOption('#page_site_add', xid);
        assert.match(await page.innerText('#site_preview'), /qa.readers/);
        await page.selectOption('#site_layout', 'rows');
        await page.fill('#site_limit', '3');
        assert.match(await page.innerText('#site_canvas'), /最近 3 条/);
        await page.click('#site_canvas button:last-child');
        assert.equal(await page.inputValue('#page_site_models'), '');
        await page.selectOption('#page_site_add', xid);
        await page.selectOption('#layout_view','list');
        await page.check('#layout_phone');
        assert.match(await page.innerText('#layout_preview'), /新标题/);
        await page.waitForSelector('#draft_restore:visible');
        await page.reload();
        await page.click('#draft_restore');
        assert.equal(await page.inputValue('[lay-filter=content_model_form] [name=xid]'), 'site.blog');
        await page.click('[data-tab=fields]');
        await page.dragAndDrop('#side_fields [data-index="2"]','#side_fields [data-index="1"]');
        assert.match(await page.innerText('#side_fields [data-index="1"]'), /content/);
        await page.click('[data-tab=advanced]');
        const spec = JSON.parse(await page.inputValue('#advanced_spec'));
        assert.equal(spec.pages.sitePreset, 'blog-v1');
        assert.equal(spec.fields[0].title, '新标题');
        assert.equal(spec.fields[0].validation.maxLength, 120);
        spec.fields[0].siteMetadata = {example: true};
        spec.fields.push({name:'rating',type:'integer',title:'Rating'});
        await page.click('#spec_unlock');
        await page.fill('#advanced_spec', JSON.stringify(spec));
        await page.click('#spec_apply');
        await page.waitForFunction(() => document.querySelector('#advanced_spec').readOnly);
        await page.click('[data-tab=generate]');
        await page.selectOption('#migration_field', {label:'rating'});
        await page.fill('#migration_key', 'rating_v2');
        await page.click('#migration_try');
        await page.click('#migration_apply');
        assert.match(await page.innerText('#migration_result'), /已更新/);
        const generated = page.waitForResponse(r => r.url().endsWith('/content/generate'));
        await page.click('#content_generate');
        const response = await (await generated).json();
        assert.equal(response.result, true, response.message);
        assert.equal(response.data.revision, 1);
        const saved = await (await ctx.request.get(url+'/admin/content/type?xid=site.blog')).json();
        assert.equal(JSON.parse(saved.data.specJson).fields.find(f => f.name === 'rating').storage.key, 'rating_v2');
        assert.equal(await page.isVisible('#draft_restore'), false);
        assert.deepEqual(JSON.parse(saved.data.specJson).fields[0], spec.fields[0]);
        await page.click('[data-tab=history]');
        await page.waitForFunction(() => document.querySelector('#model_versions').value === '1');
        await page.click('#model_compare');
        await page.waitForFunction(() => document.querySelector('#model_prior').textContent.includes('rating'));
        await page.click('[data-tab=generate]');
        assert.match(await page.innerText('#generate_database'), /f_rating/);
        await post('/admin/plugin/enable', {name:'site.blog'});
        const feedRequests = [];
        page.on('request', r => { if (r.url().includes('/api/plugin/qa.readers/list?')) feedRequests.push(r.url()); });
        await page.goto(url + '/plugin/site.blog');
        assert.equal(await page.getAttribute('.content-feeds', 'data-layout'), 'rows');
        assert.equal(await page.locator('style[data-content-theme="ink"]').count(), 1);
        await page.waitForSelector('.content-feeds li');
        assert.deepEqual(await page.locator('.content-feeds li').allTextContents(), ['Visible & <plain>']);
        await page.goto(url + '/admin/view/content/pack-store');
        await page.selectOption('[data-model]', 'site.blog');
        await page.locator('[data-remote] summary').click();
        await page.getByRole('button', {name:'登记到本机'}).click();
        await page.waitForSelector('[data-pack="qa.note"]');
        await page.locator('[data-pack="qa.note"] button').click();
        await page.waitForSelector('[data-save]:enabled');
        assert.match(await page.innerText('[data-impact]'), /content.like.*\nqa.note 0.1.0/);
        await page.click('[data-cancel]');
        await page.fill('[data-query]', 'content.like');
        for (const [action, rev] of [['预检安装', 2], ['预检移除', 3]]) {
            await page.getByRole('button', {name:action, exact:true}).click();
            await page.click('[data-save]', {timeout:6000}).catch(async e => {
                console.error(await page.innerText('[data-impact]')); throw e;
            });
            await page.waitForFunction(n => document.querySelector('[data-status]').textContent.includes('已保存修订 ' + n), rev);
            const model = await (await ctx.request.get(url+'/admin/content/type?xid=site.blog')).json();
            const capabilities = JSON.parse(model.data.specJson).capabilities;
            assert.equal(!!capabilities.find(c => c.key === 'content.like'), rev === 2);
            assert.equal(capabilities.find(c => c.key === 'content.category').config.maxDepth, 1);
        }
        await page.click('[data-lock]');
        await page.waitForSelector('[data-save]:enabled');
        assert.match(await page.innerText('[data-impact]'), /content.category/);
        await page.click('[data-cancel]');
        const taskModel = {xid:'qa.tasks', title:'Tasks', fields:[{name:'title', type:'text'},
            {name:'legacyNote', type:'text', validation:{legacyExtension:1}}], capabilities:[{key:'content.import-export'}]};
        await post('/admin/content/save', taskModel);
        await post('/admin/content/generate', {xid:taskModel.xid});
        await post('/admin/plugin/enable', {name:taskModel.xid});
        for (let i = 1; i <= 21; i++)
            await post('/admin/api/plugin/qa.tasks/task/create', {taskType:'qa.test', targetType:'article', targetId:i});
        await page.goto(url + '/admin');
        const tasks = page.locator('a[menu-url="/admin/view/plugin/qa.tasks/tasks"]').first();
        await tasks.waitFor({state:'attached'});
        await tasks.dispatchEvent('click');
        const board = page.locator('.managed-task-page');
        const targets = board.locator('.layui-table-main [data-field="targetId"]');
        await targets.first().waitFor();
        assert.equal(await targets.count(), 20);
        await board.locator('.layui-laypage-next').click();
        assert.deepEqual(await targets.allTextContents(), ['1']);
        await board.locator('.layui-table-main [lay-event=detail]').click();
        const taskDetail = page.locator('.managed-task-detail');
        await taskDetail.waitFor();
        assert.match(await taskDetail.innerText(), /article \/ 1/);
        await taskDetail.locator('[id^=TaskDetailClose_]').click();
        await taskDetail.waitFor({state:'hidden'});
        await post('/admin/plugin/enable', {name:'billing'});
        const member = await post('/api/v1/register', {username:'reader_browser',password}, {Origin:url});
        const billing = await (await ctx.request.get(url + '/admin/billing/state')).json();
        await post('/admin/billing/adjust', {member_id:member.data.id, amount_micros:1000000,
            operation_id:'browser.topup', reason:'Fixture'}, {Origin:url,'X-CSRF-Token':billing.data.csrf_token});
        await post('/api/v1/login', {identifier:'reader_browser',password}, {Origin:url});
        await page.goto(url + '/api/plugin/' + xid + '/access/checkout?contentId=' + paidId);
        await page.click('#purchase');
        await page.waitForSelector('#read:visible').catch(async e => {console.error(await page.innerText('#message')); throw e;});
        await page.click('#orders summary');
        await page.waitForFunction(() => document.querySelector('#receipts').innerText.includes('已支付'));
        await page.click('#read');
        assert.match(await page.innerText('h1'), /Paid article/);
        await page.goto(url + '/plugin/site.blog');
        await page.waitForSelector('.content-feeds li:nth-child(2)');
        assert.match(await page.innerText('.content-feeds'), /Paid article/);
        assert.deepEqual(feedRequests, []);
        console.log('PASS Chrome theme, filtered site feed, pack store installation and removal, member checkout');
        assert.deepEqual(errors, []);
        console.log('PASS Chrome preset switching, JSON roundtrip and revision-bound generation');
    } finally { await browser.close(); }
})().catch(e => { console.error(e); process.exitCode = 1; });
