<section id="content-like" data-api="{{$likeApi}}" data-content="{{$content.id}}" data-storage-key="{{$likeVisitorStorageKey}}">
  {{#if:allowLike}}<button type="button" aria-pressed="false">点赞</button>{{#end}}
  <span data-count>{{$content.likeCount}}</span> 次点赞
  <p role="status"></p>
</section>
<script>
(() => {
  const section = document.getElementById('content-like');
  const button = section.querySelector('button');
  if (!button) return;
  const contentId = Number(section.dataset.content);
  let cookieKey = 'visitor_anonymous';
  try {
    cookieKey = localStorage.getItem(section.dataset.storageKey) ||
      Array.from(crypto.getRandomValues(new Uint8Array(16)), byte => byte.toString(16).padStart(2, '0')).join('');
    localStorage.setItem(section.dataset.storageKey, cookieKey);
  } catch (_) {}
  function requestUrl(path) {
    const url = new URL(section.dataset.api + '/' + path, location.origin);
    const page = new URL(location.href);
    for (const name of ['accessPassword', 'readLevel']) if (page.searchParams.has(name)) url.searchParams.set(name, page.searchParams.get(name));
    return url;
  }
  let liked = false;
  async function refresh() {
    const url = requestUrl('status');
    url.searchParams.set('contentId', contentId);
    url.searchParams.set('cookieKey', cookieKey);
    const response = await fetch(url, {referrerPolicy: 'no-referrer'});
    const value = await response.json();
    if (!value.result) throw new Error(value.message);
    liked = value.liked;
    button.textContent = liked ? '取消点赞' : '点赞';
    button.setAttribute('aria-pressed', String(liked));
    section.querySelector('[data-count]').textContent = value.likeCount;
  }
  const feedback = section.querySelector('[role=status]');
  button.addEventListener('click', async () => {
    button.disabled = true;
    try {
      const token = document.cookie.split(';').map(cookie => cookie.trim()).find(cookie => cookie.startsWith('MCSRF='));
      const headers = {'Content-Type': 'application/json'};
      if (token) headers['X-CSRF-Token'] = token.slice(6);
      const response = await fetch(requestUrl(liked ? 'cancel' : 'create'), {method: 'POST', headers,
        body: JSON.stringify({contentId, cookieKey}), referrerPolicy: 'no-referrer'});
      const value = await response.json();
      if (!value.result) throw new Error(value.message);
      await refresh();
    } catch (error) { feedback.textContent = error.message; }
    finally { button.disabled = false; }
  });
  button.disabled = true;
  refresh().catch(error => { feedback.textContent = error.message; }).finally(() => { button.disabled = false; });
})();
</script>
