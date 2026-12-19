const { chromium } = require('playwright');
const assert = require('node:assert/strict');
const [port, [name, value]] = JSON.parse(require('node:fs').readFileSync(0, 'utf8'));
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
        page.on('dialog', d => {if (d.type() === 'confirm' && d.message().includes('确认保存并生成')) return d.accept(); errors.push(d.message()); console.error(d.message()); d.dismiss();});
        await page.goto(url + '/admin/view/content/editor');
        for (const [preset, xid] of [['downloads-v1','site.downloads'], ['blog-v1','site.blog']]) {
            await page.selectOption('#content_preset', preset);
            await page.click('#content_template');
            assert.equal(await page.inputValue('[lay-filter=content_model_form] [name=xid]'), xid);
            assert.match(await page.innerText('#content_state'), /已载入/);
        }
        await page.click('[data-tab=advanced]');
        const spec = JSON.parse(await page.inputValue('#advanced_spec'));
        assert.equal(spec.pages.sitePreset, 'blog-v1');
        spec.fields.push({name:'rating',type:'integer',title:'Rating'});
        await page.click('#spec_unlock');
        await page.fill('#advanced_spec', JSON.stringify(spec));
        await page.click('#spec_apply');
        await page.waitForFunction(() => document.querySelector('#advanced_spec').readOnly);
        const generated = page.waitForResponse(r => r.url().endsWith('/content/generate'));
        await page.click('#content_generate');
        const response = await (await generated).json();
        assert.equal(response.result, true, response.message);
        assert.equal(response.data.revision, 1);
        const saved = await (await ctx.request.get(url+'/admin/content/type?xid=site.blog')).json();
        assert.ok(JSON.parse(saved.data.specJson).fields.some(f => f.name === 'rating'));
        await page.click('[data-tab=history]');
        await page.waitForFunction(() => document.querySelector('#model_versions').value === '1');
        await page.click('#model_compare');
        await page.waitForFunction(() => document.querySelector('#model_prior').textContent.includes('rating'));
        await page.click('[data-tab=generate]');
        assert.match(await page.innerText('#generate_database'), /f_rating/);
        assert.deepEqual(errors, []);
        console.log('PASS Chrome preset switching, JSON roundtrip and revision-bound generation');
    } finally { await browser.close(); }
})().catch(e => { console.error(e); process.exitCode = 1; });
