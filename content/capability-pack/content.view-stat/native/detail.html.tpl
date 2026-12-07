<section id="content-view-stat" data-api="{{$viewApi}}" data-content="{{$content.id}}" data-storage-key="{{$viewVisitorStorageKey}}">
  <span data-views>{{$content.viewCount}}</span> 次访问 · <span data-unique>{{$content.uniqueViewCount}}</span> 位访客
</section>
{{#if:recordView}}
<script>
(() => {
  const section = document.getElementById('content-view-stat');
  const page = new URL(location.href);
  const contentId = Number(section.dataset.content);
  let visitorKey = 'visitor_anonymous';
  try {
    visitorKey = localStorage.getItem(section.dataset.storageKey) ||
      Array.from(crypto.getRandomValues(new Uint8Array(16)), byte => byte.toString(16).padStart(2, '0')).join('');
    localStorage.setItem(section.dataset.storageKey, visitorKey);
  } catch (_) {}
  function requestUrl(path) {
    const url = new URL(section.dataset.api + '/' + path, location.origin);
    for (const name of ['accessPassword', 'readLevel']) if (page.searchParams.has(name)) url.searchParams.set(name, page.searchParams.get(name));
    return url;
  }
  async function record() {
    const token = document.cookie.split(';').map(cookie => cookie.trim()).find(cookie => cookie.startsWith('MCSRF='));
    const headers = {'Content-Type': 'application/json'};
    if (token) headers['X-CSRF-Token'] = token.slice(6);
    const reference = document.referrer ? new URL(document.referrer) : null;
    const referer = reference ? reference.origin + reference.pathname : '';
    const response = await fetch(requestUrl('record'), {method: 'POST', headers,
      body: JSON.stringify({contentId, visitorKey, referer}), referrerPolicy: 'no-referrer'});
    if (!(await response.json()).result) return;
    const url = requestUrl('status');
    url.searchParams.set('contentId', contentId);
    const status = await fetch(url, {referrerPolicy: 'no-referrer'}).then(reply => reply.json());
    if (status.result) {
      section.querySelector('[data-views]').textContent = status.viewCount;
      section.querySelector('[data-unique]').textContent = status.uniqueViewCount;
    }
  }
  record().catch(() => {});
})();
</script>
{{#end}}
