<label>专题 <select form="content-search" name="topicId">
  <option value="0">全部</option>
  {{#foreach:topicOptions}}<option value="{{$id}}"{{#if:selected}} selected{{#end}}>{{$label}}</option>{{#end}}
</select></label>
{{#if:topicId}}<input form="content-pagination" type="hidden" name="topicId" value="{{$topicId}}">{{#end}}
