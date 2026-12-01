<section id="comments" aria-labelledby="comment-title">
  <h2 id="comment-title">评论 <span>{{$content.visibleCommentCount}}</span></h2>
  <ol>{{#foreach:commentRows}}<li><strong>{{$authorName}}</strong><p>{{$body}}</p></li>{{#end}}</ol>
  {{#if:showCommentForm}}
  <form id="comment-form" action="{{$commentCreatePath}}" method="post" data-content-id="{{$content.id}}">
    <label>昵称 <input name="authorName" maxlength="{{$commentMaxAuthor}}" autocomplete="nickname"></label>
    <label>评论 <textarea name="body" maxlength="{{$commentMaxBody}}" required></textarea></label>
    <button type="submit">提交评论</button>
    <p role="status"></p>
  </form>
  <script>
  (() => {
    const form = document.getElementById('comment-form');
    const feedback = form.querySelector('[role=status]');
    const startedAt = Date.now();
    form.addEventListener('submit', async event => {
      event.preventDefault();
      const button = form.querySelector('button');
      button.disabled = true;
      const url = new URL(form.action);
      const page = new URL(location.href);
      for (const key of ['accessPassword', 'readLevel']) {
        if (page.searchParams.has(key)) url.searchParams.set(key, page.searchParams.get(key));
      }
      const csrf = document.cookie.split(';').map(cookie => cookie.trim()).find(cookie => cookie.startsWith('MCSRF='));
      const headers = {'Content-Type': 'application/json'};
      if (csrf) headers['X-CSRF-Token'] = csrf.slice(6);
      const body = Object.fromEntries(new FormData(form));
      body.contentId = Number(form.dataset.contentId);
      body.startedAt = startedAt;
      try {
        const response = await fetch(url, {method: 'POST', headers, body: JSON.stringify(body), referrerPolicy: 'no-referrer'});
        const reply = await response.json();
        if (!response.ok || !reply.result) throw new Error(reply.message || '提交失败');
        if (reply.status === 1) location.reload();
        else { form.reset(); feedback.textContent = '评论已提交，等待审核'; }
      } catch (error) {
        feedback.textContent = error.message;
      } finally {
        button.disabled = false;
      }
    });
  })();
  </script>
  {{#end}}
</section>
