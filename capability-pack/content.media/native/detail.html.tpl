{{#if:content.mediaList}}
<section aria-label="媒体资源">
  {{#if:content.coverMediaUrl}}<img src="{{$content.coverMediaUrl}}" alt="{{$content.title}}" loading="lazy">{{#end}}
  <ul>{{#foreach:content.mediaList}}<li><a href="{{$url}}">{{$title}}</a></li>{{#end}}</ul>
</section>
{{#end}}
