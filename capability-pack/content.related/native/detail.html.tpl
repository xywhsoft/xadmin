{{#if:content.relatedList}}
<section aria-labelledby="related-title">
  <h2 id="related-title">相关推荐</h2>
  <ul>{{#foreach:content.relatedList}}<li><a href="?id={{$id}}">{{$title}}</a></li>{{#end}}</ul>
</section>
{{#end}}
