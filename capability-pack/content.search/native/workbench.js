(() => {
  function mount(root) {
    const xid = encodeURIComponent(root.dataset.xid);
    const admin = '/admin/api/plugin/' + xid + '/search/';
    const publicApi = '/api/plugin/' + xid + '/search/';
    const panel = name => root.querySelector(`[data-${name}]`);
    const status = root.querySelector('[role=status]');
    const query = panel('query'), rebuild = panel('rebuild');
    const previous = panel('prev'), next = panel('next');
    let page = 1;
    let busy = false;

    async function request(path, method = 'GET') {
      const response = await fetch(path, {method});
      const payload = await response.json();
      if (!response.ok || !payload.result) throw new Error(payload.message || '操作失败');
      return payload;
    }

    async function run(operation) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await operation(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function definitions(name, entries) {
      const list = panel(name);
      list.replaceChildren();
      for (const [label, value] of entries) {
        if (value === undefined) continue;
        const title = document.createElement('dt'), description = document.createElement('dd');
        title.textContent = label;
        description.textContent = value;
        list.append(title, description);
      }
    }

    function highlight(cell, text, normalized) {
      text = text || '';
      const normalize = value => value.replace(/[A-Z]/g, letter => letter.toLowerCase());
      const source = normalize(text);
      const terms = normalize(normalized || '').split(' ').filter(Boolean);
      let start = 0;
      while (start < text.length) {
        let hit = -1, width = 0;
        for (const term of terms) {
          const index = source.indexOf(term, start);
          if (index >= 0 && (hit < 0 || index < hit || (index === hit && term.length > width))) {
            hit = index;
            width = term.length;
          }
        }
        if (hit < 0) { cell.append(document.createTextNode(text.slice(start))); return; }
        cell.append(document.createTextNode(text.slice(start, hit)));
        const mark = document.createElement('mark');
        mark.textContent = text.slice(hit, hit + width);
        cell.append(mark);
        start = hit + width;
      }
    }

    async function search(newPage) {
      const args = new URLSearchParams(new FormData(query));
      const endpoint = args.get('scope') === 'public' ? publicApi : admin;
      args.delete('scope');
      args.set('page', newPage);
      const result = await request(endpoint + 'query?' + args);
      page = result.page;
      previous.disabled = page <= 1;
      next.disabled = result.queryTooShort || page * result.pageSize >= result.count;
      panel('page').textContent = `第 ${page} 页，共 ${result.count} 条`;
      panel('query-info').textContent = result.queryTooShort ? `搜索词短于 ${result.minQueryLength} 字节` :
        result.normalizedQuery || '';
      definitions('weights', [
        ['精确标题', result.exactTitleWeight], ['标题前缀', result.prefixTitleWeight], ['标题', result.titleWeight],
        ['关键词', result.keywordWeight], ['摘要', result.summaryWeight], ['正文', result.bodyWeight],
        ['完整短语', result.exactPhraseWeight], ['分词覆盖', result.termCoverageWeight], ['中文二元词', result.cjkBigramWeight],
        ['新鲜度', result.freshnessWeight], ['结果上限', result.maxResultLimit],
      ]);
      const rows = panel('results');
      rows.replaceChildren();
      for (const item of result.data) {
        const row = rows.insertRow();
        highlight(row.insertCell(), item.title, result.normalizedQuery);
        highlight(row.insertCell(), item.searchSnippet, result.normalizedQuery);
        for (const key of ['searchScore', 'searchBaseScore', 'exactPhraseScore', 'termCoverageScore', 'cjkBigramScore', 'freshnessScore'])
          row.insertCell().textContent = item[key] ?? '';
      }
    }

    async function stats() {
      const {data} = await request(admin + 'stats');
      definitions('index-status', [['正文记录', data.contentCount], ['索引记录', data.indexCount],
        ['缺少索引', data.missingCount], ['待更新', data.dirtyCount], ['最新索引时间', data.lastUpdateText]]);
    }

    query.onsubmit = event => { event.preventDefault(); run(() => search(1)); };
    previous.onclick = () => run(() => search(page - 1));
    next.onclick = () => run(() => search(page + 1));
    rebuild.onsubmit = event => {
      event.preventDefault();
      run(async () => {
        const result = await request(admin + 'rebuild?' + new URLSearchParams(new FormData(rebuild)), 'POST');
        rebuild.elements.limit.max = result.maxRebuildRows;
        rebuild.elements.offset.value = result.nextOffset;
        panel('rebuild-result').textContent = `偏移 ${result.offset}，更新 ${result.indexed} 条，任务 #${result.backgroundTaskId}` +
          (result.hasMore ? `，下批偏移 ${result.nextOffset}` : '');
        await stats();
      });
    };
    run(stats);
  }

  for (const root of document.querySelectorAll('[data-search-panel]:not([data-search-ready])')) {
    root.dataset.searchReady = 'true';
    mount(root);
  }
})();
