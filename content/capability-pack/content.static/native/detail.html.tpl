<!doctype html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>{{$title}}</title>
</head>
<body>
  <main class="page">
    <article class="article">
      <h1>{{$title}}</h1>
      <div class="meta">{{$updateTimeText}}</div>
      <div class="summary">{{#static_html:'summary'}}</div>
      <div class="groups">{{#static_html:'display_groups'}}</div>
      <div class="content-body">{{#static_html:'content'}}</div>
    </article>
  </main>
</body>
</html>
