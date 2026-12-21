#include "engine-internal.h"
#include "dom.h"
#include "js.h"
#include "web-bootstrap.h"
#include "version.h"
#include <sys/random.h>
#include <time.h>
#include <unistd.h>
struct timer {unsigned id;double due,delay;int interval;};
struct cb_dom {struct cb_page *page;struct cb_js *js;int socket,dirty,geometry_dirty,images_pending,loaded,last_state,gesture;double scroll,created;struct timer timers[64];unsigned timer_count,fetch_count,fetches[32],current_script;size_t text_bytes;};
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static char *number(unsigned n){return g_strdup_printf("%u",n);}
static char *boolean(int value){return g_strdup(value?"true":"false");}
static char *quote(const char *s){if(!s)return g_strdup("null");GString *out=g_string_new("\"");for(const unsigned char *p=(const unsigned char *)s;*p;p++){if(*p=='"'||*p=='\\')g_string_append_printf(out,"\\%c",*p);else if(*p<32)g_string_append_printf(out,"\\u%04x",*p);else g_string_append_c(out,*p);}g_string_append_c(out,'"');return g_string_free(out,FALSE);}
/* Decode fetch text without treating an embedded NUL as end-of-body. */
static char *quote_body(const char *s,size_t size){
    GString *out=g_string_new("\"");
    for(size_t i=0;i<size;){
        unsigned char c=(unsigned char)s[i];
        if(c<32){g_string_append_printf(out,"\\u%04x",c);i++;}
        else if(c=='"'||c=='\\'){g_string_append_printf(out,"\\%c",c);i++;}
        else if(c<128){g_string_append_c(out,c);i++;}
        else{gunichar cp=g_utf8_get_char_validated(s+i,(gssize)(size-i));
            if(cp==(gunichar)-1||cp==(gunichar)-2){g_string_append_unichar(out,0xfffd);i++;}
            else{size_t n=(size_t)(g_utf8_next_char(s+i)-(s+i));g_string_append_len(out,s+i,n);i+=n;}}
        if(out->len>1024*1024-8192){g_string_free(out,TRUE);return NULL;}
    }
    g_string_append_c(out,'"');return g_string_free(out,FALSE);
}
static struct node *node(struct cb_dom *d,const char *id){char *end;unsigned long n=strtoul(id,&end,10);return *id&&!*end&&n&&n<=d->page->nodes->len?g_ptr_array_index(d->page->nodes,n-1):NULL;}
static int attached(struct node *n){unsigned depth=0;while(n&&n->parent&&depth++<=DEPTH_LIMIT)n=n->parent;return n&&n==n->page->root;}
static void detach(struct node *n){struct node *p=n->parent;if(!p)return;struct node **at=&p->first,*previous=NULL;while(*at&&*at!=n){previous=*at;at=&(*at)->next;}if(*at){*at=n->next;if(p->last==n)p->last=previous;}n->next=NULL;n->parent=NULL;}
static void append(struct node *parent,struct node *child,struct node *before){detach(child);child->parent=parent;struct node **at=&parent->first;while(*at&&*at!=before)at=&(*at)->next;child->next=*at;*at=child;if(!child->next)parent->last=child;}
static unsigned subtree_depth(struct node *n){unsigned max=0;for(struct node *c=n->first;c;c=c->next){unsigned v=subtree_depth(c);if(v>max)max=v;}return max+1;}
/* Fragment parsing is transactional. The temporary parser owns every allocation
 * until all document quotas are checked. Its scripts, styles and resource catalog
 * are deliberately discarded: DOM markup never grants a new network request or
 * an additional script execution path. */
static int insert_html(struct cb_dom *d,struct node *target,const char *position,const char *html){
    struct cb_page *p=d->page;struct node *parent=target,*before=NULL;
    int replace=!strcmp(position,"replace");
    if(!replace&&strcmp(position,"beforeend")&&strcmp(position,"afterbegin")){
        parent=target->parent;if(!parent||parent==p->root)return -1;
        if(!strcmp(position,"beforebegin"))before=target;
        else if(!strcmp(position,"afterend"))before=target->next;
        else return -1;
    }else if(!strcmp(position,"afterbegin"))before=target->first;
    if(parent->tag[0]=='#'||cb_engine_is_void(parent->tag)||strlen(html)>60000||!g_utf8_validate(html,-1,NULL))return -1;
    size_t bytes=strlen(html);if(bytes>4*TEXT_LIMIT-d->text_bytes)return -1;
    struct cb_page *fragment=cb_page_parse(html,bytes,p->base);if(!fragment)return -1;
    unsigned depth=0;for(struct node *at=parent;at;at=at->parent)depth++;
    if(fragment->parse_incomplete||fragment->node_count-1>NODE_LIMIT-p->node_count||
       depth+subtree_depth(fragment->root)-1>DEPTH_LIMIT||
       fragment->control_count>CONTROL_LIMIT-p->control_count||fragment->control_overflow){cb_page_free(fragment);return -1;}
    if(replace)while(target->first)detach(target->first);
    for(guint i=1;i<fragment->nodes->len;i++){
        struct node *child=g_ptr_array_index(fragment->nodes,i);
        child->page=p;child->uid=(unsigned)++p->node_count;child->control=NULL;child->resource=SIZE_MAX;
        child->image_pending=0;
        /* Fragment resource URLs remain inert, including inline data images. */
        g_clear_pointer(&child->src,g_free);
        if(child->inline_image){cairo_surface_destroy(child->inline_image);child->inline_image=NULL;}
        g_ptr_array_add(p->nodes,child);
    }
    while(fragment->root->first)append(parent,fragment->root->first,before);
    g_ptr_array_set_size(fragment->nodes,1);cb_page_free(fragment);
    d->text_bytes+=bytes;d->dirty=d->geometry_dirty=1;return 0;
}
/* Bounded HTML serialization uses attributes rather than resolved URL fields,
 * preserving relative references and preventing double entity decoding. */
#define SERIALIZE_LIMIT (128u*1024u)
static int html_append(GString *out,const char *value){size_t length=strlen(value);if(length>SERIALIZE_LIMIT-out->len)return -1;g_string_append(out,value);return 0;}
static int html_escape(GString *out,const char *value,int attribute){
    for(const char *s=value;*s;s++){
        const char *entity=*s=='&'?"&amp;":*s=='<'?"&lt;":*s=='>'?"&gt;":attribute&&*s=='\"'?"&quot;":NULL;
        if(entity){if(html_append(out,entity))return -1;}else{if(out->len>=SERIALIZE_LIMIT)return -1;g_string_append_c(out,*s);}
    }return 0;
}
static int serialize_html(const struct node *n,GString *out){
    if(n->text)return n->parent&&cb_engine_in_words("script style",n->parent->tag)?html_append(out,n->text):html_escape(out,n->text,0);
    if(html_append(out,"<")||html_append(out,n->tag))return -1;
    GList *keys=n->attrs?g_hash_table_get_keys(n->attrs):NULL;keys=g_list_sort(keys,(GCompareFunc)strcmp);
    int failed=0;for(GList *at=keys;at&&!failed;at=at->next){const char *key=at->data;
        failed=html_append(out," ")||html_append(out,key)||html_append(out,"=\"")||html_escape(out,g_hash_table_lookup(n->attrs,key),1)||html_append(out,"\"");}
    g_list_free(keys);if(failed||html_append(out,">"))return -1;
    if(cb_engine_is_void(n->tag))return 0;
    for(const struct node *c=n->first;c;c=c->next)if(serialize_html(c,out))return -1;
    return html_append(out,"</")||html_append(out,n->tag)||html_append(out,">");
}
/* A selector list is matched during one tree walk, so results remain unique and
 * in document order. Quoted attribute commas and :not() commas are not split. */
static int matches_list(const struct node *n,const char *selector){
    char copy[1025];if(strlen(selector)>=sizeof copy)return 0;strcpy(copy,selector);
    char *start=copy,quote=0;unsigned nesting=0;int match=0;
    for(char *at=copy;;at++){
        char ch=*at;if(ch=='\\'&&at[1]){at++;continue;}
        if(quote){if(ch==quote)quote=0;}
        else if(ch=='\"'||ch=='\'')quote=ch;
        else if(ch=='['||ch=='(')nesting++;
        else if((ch==']'||ch==')')&&nesting)nesting--;
        if(!ch||(ch==','&&!quote&&!nesting)){*at=0;char *part=g_strstrip(start);if(*part&&cb_engine_selector_matches(n,part))match=1;if(!ch)break;start=at+1;}
    }return match;
}
static void emit(struct cb_dom *d,unsigned type,unsigned a,unsigned b,const char *text,int fd){struct cb_message m={.type=type,.fd=fd,.a=a,.b=b};if(text)snprintf(m.text,sizeof m.text,"%.8191s",text);cb_send(d->socket,&m);if(fd>=0)close(fd);}
static void log_message(void *opaque,unsigned level,const char *text){emit(opaque,CB_CONSOLE,level,0,text,-1);}
static void refresh_controls(struct cb_dom *d){
    cb_engine_init_controls(d->page,d->page->root);
    for(size_t i=0;i<d->page->control_count;i++){struct control *c=&d->page->controls[i];struct node *form=c->node->parent;while(form&&!cb_engine_tag_is(form,"form"))form=form->parent;c->form=c->node->external_form?cb_engine_form_id(d->page->root,c->node->external_form):form;}
}
static int set_attr(struct cb_dom *d,struct node *n,const char *name,const char *value){
    struct cb_page *p=d->page;
    if(n->tag[0]=='#'||!*name||strlen(name)>31||(value&&strlen(value)>ATTR_LIMIT))return -1;
    for(const char *p=name;*p;p++)if(!cb_engine_name_char(*p)&&*p!=':')return -1;
    if(!n->attrs)n->attrs=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    char *key=g_ascii_strdown(name,-1);if(value&&g_hash_table_size(n->attrs)>=64&&!g_hash_table_contains(n->attrs,key)){g_free(key);return -1;}
    int image_source=!strcmp(key,"src")&&cb_engine_tag_is(n,"img");
    if(image_source&&n->image_generation==UINT32_MAX){g_free(key);return -1;}
    if(value)g_hash_table_replace(n->attrs,g_strdup(key),g_strdup(value));else g_hash_table_remove(n->attrs,key);
    char **slot=NULL;
#define ATTR(k,f) if(!strcmp(key,k))slot=&n->f
    ATTR("id",id);ATTR("class",classes);ATTR("style",inline_css);ATTR("alt",alt);ATTR("name",name);ATTR("value",value);ATTR("type",type);ATTR("action",action);ATTR("method",method);ATTR("placeholder",placeholder);ATTR("form",external_form);ATTR("formaction",submit_action);ATTR("formmethod",submit_method);
#undef ATTR
    if(slot){g_free(*slot);*slot=g_strdup(value);}
    if(!strcmp(key,"href")){g_free(n->href);n->href=value&&cb_engine_tag_is(n,"a")?cb_engine_resolve_url(d->page,value):NULL;}
    if(!strcmp(key,"hidden"))n->hidden=value!=NULL;
    if(!strcmp(key,"disabled"))n->disabled=value!=NULL;
    if(!strcmp(key,"readonly"))n->readonly=value!=NULL;
    if(!strcmp(key,"checked")){n->checked=value!=NULL;if(n->control)n->control->checked=n->checked;}
    if(!strcmp(key,"value")&&n->control){g_free(n->control->value);n->control->value=cb_engine_bounded_value(value?value:"",n->control->kind==C_TEXTAREA);n->control->cursor=strlen(n->control->value);}
    if(!strcmp(key,"type")&&n->control&&cb_engine_tag_is(n,"input"))n->control->kind=value&&!g_ascii_strcasecmp(value,"password")?C_PASSWORD:C_TEXT;
    if(image_source){
        n->image_generation++;
        size_t count=p->resource_count;
        int data=value&&!g_ascii_strncasecmp(value,"data:",5);
        n->resource=value&&*value&&!data?cb_engine_discover_resource(p,CB_RESOURCE_IMAGE,value):SIZE_MAX;
        g_clear_pointer(&n->src,g_free);
        if(n->inline_image){p->image_pixels-=(size_t)cairo_image_surface_get_width(n->inline_image)*cairo_image_surface_get_height(n->inline_image);cairo_surface_destroy(n->inline_image);n->inline_image=NULL;}
        if(data){n->src=g_strdup(value);cb_engine_inline_images(p);}
        struct resource *resource=n->resource<p->resource_count?&p->resources[n->resource]:NULL;
        n->image_pending=value&&(!resource||resource->loaded||resource->failed);
        if(n->image_pending)d->images_pending=1;
        if(p->resource_count>count){struct cb_message m={.type=CB_RESOURCE_REQUEST,.a=(unsigned)n->resource,.b=CB_RESOURCE_IMAGE,.c=1,.fd=-1};
            snprintf(m.text,sizeof m.text,"%s",p->resources[n->resource].url);cb_send(d->socket,&m);}
    }
    if(cb_engine_tag_is(n,"img")&&!strcmp(key,"width"))n->image_width=value?cb_engine_image_dimension(value,strlen(value)):0;
    if(cb_engine_tag_is(n,"img")&&!strcmp(key,"height"))n->image_height=value?cb_engine_image_dimension(value,strlen(value)):0;
    g_free(key);d->dirty=d->geometry_dirty=1;return 0;
}
static void query_nodes(struct node *root,const char *selector,int id,int include,GString *out,unsigned *count){
    if(include&&root->tag[0]!='#'&&((id&&root->id&&!strcmp(root->id,selector))||(!id&&matches_list(root,selector)))){if((*count)++)g_string_append_c(out,',');g_string_append_printf(out,"%u",root->uid);}
    for(struct node *c=root->first;c;c=c->next)query_nodes(c,selector,id,1,out,count);
}
/* Form label extraction intentionally truncates at VALUE_LIMIT and omits hidden
 * nodes. DOM textContent includes hidden text and has the larger host-result
 * budget; sharing that helper silently truncated normal page data at 4095 bytes. */
static int dom_text(const struct node *n,GString *out){
    if(n->text){size_t size=strlen(n->text);if(size>TEXT_LIMIT-out->len)return -1;g_string_append_len(out,n->text,size);}
    for(const struct node *c=n->first;c;c=c->next)if(dom_text(c,out))return -1;
    return 0;
}
static char *get(struct cb_dom *d,struct node *n,const char *key){
    if(!strcmp(key,"nodeType"))return number(n==d->page->root?9:n->text?3:1);
    if(!strcmp(key,"nodeName")){char *name=g_ascii_strup(n->tag,-1),*out=quote(n->tag[0]=='#'?n->tag:name);g_free(name);return out;}
    if(!strcmp(key,"parentNode"))return number(n->parent?n->parent->uid:0);
    if(!strcmp(key,"nextSibling"))return number(n->next?n->next->uid:0);
    if(!strcmp(key,"childNodes")){GString *out=g_string_new("[");for(struct node *c=n->first;c;c=c->next)g_string_append_printf(out,"%s%u",c==n->first?"":",",c->uid);g_string_append_c(out,']');return g_string_free(out,FALSE);}
    if(!strcmp(key,"textContent")||!strcmp(key,"data")){GString *out=g_string_new(NULL);char *text=dom_text(n,out)?NULL:quote(out->str);g_string_free(out,TRUE);if(text&&strlen(text)>TEXT_LIMIT){g_free(text);text=NULL;}return text;}
    if(!strcmp(key,"value"))return quote(n->control?n->control->kind==C_SELECT&&n->control->selected>=0?n->control->options[n->control->selected].value:n->control->value:n->value?n->value:"");
    if(!strcmp(key,"checked"))return boolean(n->control?n->control->checked:n->checked);
    if(!strcmp(key,"disabled"))return boolean(n->disabled);
    if(!strcmp(key,"hidden"))return boolean(n->hidden);
    if(!strcmp(key,"title")&&n==d->page->root)return quote(d->page->title);
    if(!strcmp(key,"href"))return quote(n->href?n->href:"");
    if(!strcmp(key,"isConnected"))return boolean(attached(n));
    if((!strcmp(key,"innerHTML")||!strcmp(key,"outerHTML"))&&n->tag[0]!='#'){
        GString *out=g_string_new(NULL);int failed=0;
        if(!strcmp(key,"outerHTML"))failed=serialize_html(n,out);
        else for(struct node *c=n->first;c&&!failed;c=c->next)failed=serialize_html(c,out);
        char *result=failed?NULL:quote(out->str);g_string_free(out,TRUE);return result;
    }
    if(!strcmp(key,"activeElement"))return number(d->page->focus?d->page->focus->uid:0);
    if(cb_engine_tag_is(n,"img")){
        struct resource *r=n->resource<d->page->resource_count?&d->page->resources[n->resource]:NULL;
        cairo_surface_t *image=n->inline_image?n->inline_image:r?r->image:NULL;
        if(!strcmp(key,"currentSrc"))return quote(r?r->url:n->inline_image&&n->src?n->src:"");
        if(!strcmp(key,"imageWidth")||!strcmp(key,"imageHeight")){
            int width=!strcmp(key,"imageWidth");
            if(d->geometry_dirty&&attached(n)){cb_page_layout(d->page,d->page->width,d->page->zoom);d->geometry_dirty=0;}
            return number((unsigned)MAX(0,round(attached(n)&&n->laid_out?(width?n->w:n->h)/d->page->zoom:width?n->image_width:n->image_height)));
        }
        if(!strcmp(key,"complete"))return boolean(!r||r->loaded||r->failed);
        if(!strcmp(key,"naturalWidth"))return number(image?(unsigned)cairo_image_surface_get_width(image):0);
        if(!strcmp(key,"naturalHeight"))return number(image?(unsigned)cairo_image_surface_get_height(image):0);
    }
    return NULL;
}
/* Preflight the complete clone before allocating document nodes. Detached
 * clones retain attributes but no listeners, script slots or resource grants. */
static void clone_cost(const struct node *n,int deep,size_t *count,size_t *bytes){
    (*count)++;if(n->text)*bytes+=strlen(n->text);
    if(n->attrs){GHashTableIter it;gpointer key,value;g_hash_table_iter_init(&it,n->attrs);while(g_hash_table_iter_next(&it,&key,&value))*bytes+=strlen(key)+strlen(value);}
    if(deep)for(const struct node *c=n->first;c;c=c->next)clone_cost(c,1,count,bytes);
}
static struct node *clone_node(struct cb_page *p,const struct node *source,int deep){
    struct node *n=cb_engine_new_node(p,NULL,source->tag);unsigned uid=n->uid;*n=*source;
    n->page=p;n->uid=uid;n->parent=n->first=n->last=n->next=NULL;
    n->control=NULL;n->custom=NULL;n->attrs=NULL;n->inline_image=NULL;n->resource=SIZE_MAX;
    n->laid_out=n->clipped_out=n->image_pending=0;n->image_generation=1;n->image_notified=0;
#define COPY(field) n->field=g_strdup(source->field)
    COPY(text);COPY(id);COPY(classes);COPY(inline_css);COPY(href);COPY(alt);
    COPY(rel);COPY(media);COPY(name);COPY(value);COPY(type);COPY(action);COPY(method);COPY(placeholder);COPY(external_form);
    COPY(submit_action);COPY(submit_method);
#undef COPY
    n->src=NULL;
    if(source->attrs){n->attrs=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);GHashTableIter it;gpointer key,value;
        g_hash_table_iter_init(&it,source->attrs);while(g_hash_table_iter_next(&it,&key,&value))g_hash_table_insert(n->attrs,g_strdup(key),g_strdup(value));}
    if(deep)for(const struct node *c=source->first;c;c=c->next)append(n,clone_node(p,c,1),NULL);
    return n;
}
/* Report only properties represented by the engine. Values come from the
 * cascade used for layout, rather than reparsing the author's style text. */
static void css_pair(GString *out,const char *key,const char *value){
    char *k=quote(key),*v=quote(value);g_string_append_printf(out,"%s%s:%s",out->len>1?",":"",k,v);g_free(k);g_free(v);
}
static void css_number(GString *out,const char *key,double value,const char *unit){
    char number[G_ASCII_DTOSTR_BUF_SIZE];g_ascii_formatd(number,sizeof number,"%.12g",isfinite(value)?value:0);
    char *text=g_strconcat(number,unit,NULL);css_pair(out,key,text);g_free(text);
}
static void css_length(GString *out,const char *key,struct length l,double font){
    if(l.kind==L_AUTO)css_pair(out,key,"auto");
    else css_number(out,key,l.value*(l.kind==L_EM?font:1),l.kind==L_PERCENT?"%":"px");
}
static void css_color(GString *out,const char *key,struct color c){
    char alpha[G_ASCII_DTOSTR_BUF_SIZE];g_ascii_formatd(alpha,sizeof alpha,"%.6g",CLAMP(c.a,0,1));
    char *text=c.a>=1?g_strdup_printf("rgb(%d, %d, %d)",(int)round(c.r*255),(int)round(c.g*255),(int)round(c.b*255)):
        g_strdup_printf("rgba(%d, %d, %d, %s)",(int)round(c.r*255),(int)round(c.g*255),(int)round(c.b*255),alpha);
    css_pair(out,key,text);g_free(text);
}
static double css_available(struct cb_page *p,struct node *n){
    struct node *parent=n->parent;if(!parent||!parent->laid_out)return p->width/p->zoom;
    double basis=css_available(p,parent);struct style *s=&parent->style;
    return MAX(0,parent->w/p->zoom-2*s->border-cb_engine_length_value(s->padding[1],basis,s->font_size,1)-cb_engine_length_value(s->padding[3],basis,s->font_size,1));
}
static char *computed_style(struct cb_dom *d,struct node *n){
    struct cb_page *p=d->page;
    if(!attached(n)||n->tag[0]=='#')return g_strdup("{}");
    if(d->geometry_dirty){cb_page_layout(p,p->width,p->zoom);d->geometry_dirty=0;}
    struct style *s=&n->style;GString *out=g_string_new("{");
    const char *display[]={"inline","block","none","flex","table","table-row-group","table-row","table-cell","table-caption","grid"};
    css_pair(out,"display",display[s->display]);css_pair(out,"position",s->position==1?"relative":s->position==2?"absolute":"static");
    css_pair(out,"overflow",s->overflow?"hidden":"visible");css_pair(out,"box-sizing",s->content_box?"content-box":"border-box");
    css_color(out,"color",s->color);css_color(out,"background-color",s->background);css_color(out,"border-color",s->border_color);
    css_number(out,"font-size",s->font_size,"px");css_number(out,"font-weight",s->weight,"");css_number(out,"line-height",s->line_height*s->font_size,"px");
    css_pair(out,"font-family",s->family==1?"monospace":s->family==2?"serif":"sans-serif");
    css_pair(out,"text-align",s->align==1?"center":s->align==2?"right":"left");
    css_pair(out,"font-style",s->italic?"italic":"normal");css_pair(out,"text-decoration-line",s->underline?"underline":"none");
    css_pair(out,"white-space",s->pre?"pre-wrap":"normal");
    css_number(out,"border-width",s->border,"px");css_number(out,"column-gap",s->gap,"px");css_number(out,"row-gap",s->row_gap,"px");
    css_pair(out,"flex-direction",s->flex_column?"column":"row");css_pair(out,"flex-wrap",s->wrap?"wrap":"nowrap");
    css_number(out,"flex-grow",s->grow,"");css_number(out,"flex-shrink",s->shrink,"");css_length(out,"flex-basis",s->basis,s->font_size);
    double basis=css_available(p,n),pad[4];for(int i=0;i<4;i++)pad[i]=MAX(0,cb_engine_length_value(s->padding[i],basis,s->font_size,1));
    int inline_replaced=s->display==D_INLINE&&(cb_engine_tag_is(n,"img")||n->control);
    if(n->laid_out&&(s->display!=D_INLINE||inline_replaced)){
        css_number(out,"width",MAX(0,n->w/p->zoom-(s->content_box&&!inline_replaced?pad[1]+pad[3]+2*s->border:0)),"px");
        css_number(out,"height",MAX(0,n->h/p->zoom-(s->content_box&&!inline_replaced?pad[0]+pad[2]+2*s->border:0)),"px");
    }else{css_length(out,"width",s->width,s->font_size);css_length(out,"height",s->height,s->font_size);}
    if(s->aspect_ratio>0)css_number(out,"aspect-ratio",s->aspect_ratio,"");else css_pair(out,"aspect-ratio","auto");
    css_length(out,"min-width",s->min_width,s->font_size);css_length(out,"max-width",s->max_width,s->font_size);
    css_length(out,"min-height",s->min_height,s->font_size);css_length(out,"max-height",s->max_height,s->font_size);
    const char *sides[]={"top","right","bottom","left"};
    for(int i=0;i<4;i++){
        char key[32];g_snprintf(key,sizeof key,"margin-%s",sides[i]);css_length(out,key,s->margin[i],s->font_size);
        g_snprintf(key,sizeof key,"padding-%s",sides[i]);css_length(out,key,s->padding[i],s->font_size);
        css_length(out,sides[i],s->inset[i],s->font_size);
    }
    if(n->custom){GHashTableIter iter;gpointer key,value;unsigned count=0;g_hash_table_iter_init(&iter,n->custom);
        while(count<64&&g_hash_table_iter_next(&iter,&key,&value)){if(strlen(value)<=4096){css_pair(out,key,value);count++;}}}
    g_string_append_c(out,'}');return g_string_free(out,FALSE);
}
static char *host(void *opaque,unsigned op,size_t argc,const char *const *argv){
    struct cb_dom *d=opaque;struct cb_page *p=d->page;struct node *n=argc?node(d,argv[0]):NULL;
    if(op==1&&argc==3&&n&&strlen(argv[1])<=1024){GString *out=g_string_new("[");unsigned count=0;query_nodes(n,argv[1],!strcmp(argv[2],"id"),0,out,&count);g_string_append_c(out,']');return g_string_free(out,FALSE);}
    if(op==2&&argc==2&&n)return get(d,n,argv[1]);
    if(op==3&&argc==3&&n){
        const char *key=argv[1],*value=argv[2];size_t length=strlen(value);if(!g_utf8_validate(value,-1,NULL))return NULL;
        if(!strcmp(key,"textContent")||!strcmp(key,"data")){
            if(length>TEXT_LIMIT||d->text_bytes+length>4*TEXT_LIMIT)return NULL;
            d->text_bytes+=length;
            if(n->text){g_free(n->text);n->text=g_strdup(value);}else{struct node *c=length?cb_engine_new_node(p,NULL,"#text"):NULL;if(length&&!c)return NULL;while(n->first)detach(n->first);if(c){c->text=g_strdup(value);append(n,c,NULL);}}
            if(n->control&&(n->control->kind==C_BUTTON||n->control->kind==C_SUBMIT)){g_free(n->control->label);n->control->label=g_strdup(value);}
        }else if(!strcmp(key,"value")&&n->control){if(length>VALUE_LIMIT)return NULL;struct control *c=n->control;
            if(c->kind==C_SELECT){for(unsigned i=0;i<c->option_count;i++)if(!strcmp(c->options[i].value,value))c->selected=(int)i;}
            else{g_free(c->value);c->value=cb_engine_bounded_value(value,c->kind==C_TEXTAREA);c->cursor=strlen(c->value);c->select_all=0;}
        }else if(!strcmp(key,"checked")&&n->control)n->control->checked=!strcmp(value,"true");
        else if(!strcmp(key,"title")&&n==p->root){if(length>1024)return NULL;g_free(p->title);p->title=g_strdup(value);}
        else if(set_attr(d,n,key,(!strcmp(key,"disabled")||!strcmp(key,"hidden"))&&!strcmp(value,"false")?NULL:value))return NULL;
        d->dirty=d->geometry_dirty=1;return boolean(1);
    }
    if(op==4&&argc>=3&&n){char *name=g_ascii_strdown(argv[2],-1);char *result=NULL;
        if(!strcmp(argv[1],"get"))result=quote(n->attrs?g_hash_table_lookup(n->attrs,name):NULL);
        else if(!strcmp(argv[1],"has"))result=boolean(n->attrs&&g_hash_table_contains(n->attrs,name));
        else if(!strcmp(argv[1],"remove"))result=set_attr(d,n,name,NULL)?NULL:boolean(1);
        else if(!strcmp(argv[1],"set")&&argc==4)result=set_attr(d,n,name,argv[3])?NULL:boolean(1);
        g_free(name);return result;
    }
    if(op==5&&argc==2){const char *tag=argv[0];int text=!strcmp(tag,"#text");if(!text){if(!*tag||strlen(tag)>23)return NULL;for(const char *s=tag;*s;s++)if(!cb_engine_name_char(*s))return NULL;}
        if(strlen(argv[1])>TEXT_LIMIT||d->text_bytes+strlen(argv[1])>4*TEXT_LIMIT)return NULL;
        char *lower=g_ascii_strdown(tag,-1);struct node *made=cb_engine_new_node(p,NULL,lower);g_free(lower);if(!made)return NULL;
        if(text){made->text=g_strdup(argv[1]);d->text_bytes+=strlen(argv[1]);}return number(made->uid);
    }
    if(op==6&&argc==3&&n){struct node *child=node(d,argv[1]),*before=node(d,argv[2]);if(!child||child==p->root||n->text)return NULL;
        if(!strcmp(argv[2],"remove")){if(child->parent!=n)return NULL;detach(child);}
        else {if(before&&before->parent!=n)return NULL;unsigned depth=0;for(struct node *at=n;at;at=at->parent){if(at==child)return NULL;depth++;}if(depth+subtree_depth(child)>DEPTH_LIMIT)return NULL;if(before!=child)append(n,child,before);refresh_controls(d);}
        refresh_controls(d);if(p->focus&&!attached(p->focus))p->focus=NULL;
        d->dirty=d->geometry_dirty=1;return boolean(1);
    }
    if(op==7&&argc==1){char *url=cb_engine_resolve_url(p,argv[0]),*out=quote(url);g_free(url);return out;}
    if(op==8&&argc==0)return quote(p->base);
    if(op==9&&argc==4){unsigned id=(unsigned)strtoul(argv[1],NULL,10);for(unsigned i=0;i<d->timer_count;i++)if(d->timers[i].id==id){d->timers[i]=d->timers[--d->timer_count];break;}
        if(!strcmp(argv[0],"clear"))return boolean(1);
        double delay=strtod(argv[2],NULL);if(!isfinite(delay))delay=1;delay=CLAMP(delay,1,60000)/1000.;if(d->timer_count>=64)return NULL;
        d->timers[d->timer_count++]=(struct timer){id,now()+delay,delay,!strcmp(argv[3],"true")};return boolean(1);
    }
    if(op==10&&argc==3){unsigned id=(unsigned)strtoul(argv[0],NULL,10);char target[4096];
        if(d->fetch_count>=32||cb_url_resolve(p->base,argv[1],target))return NULL;
        d->fetches[d->fetch_count++]=id;emit(d,CB_WEB_REQUEST,id,!strcmp(argv[2],"omit")?0:1,target,-1);return boolean(1);
    }
    if(op==11&&argc==4){struct cb_storage_write *write=g_new0(struct cb_storage_write,1);write->version=1;write->local=!strcmp(argv[0],"local");write->operation=!strcmp(argv[1],"set")?0:!strcmp(argv[1],"remove")?1:2;
        if(!cb_engine_remote_url(p->base)||cb_policy_opaque(p->policy)){g_free(write);return NULL;}
        if(strlen(argv[2])>=sizeof write->key||strlen(argv[3])>=sizeof write->value){g_free(write);return NULL;}strcpy(write->key,argv[2]);strcpy(write->value,argv[3]);
        int fd=cb_document_fd((const char *)write,sizeof *write);g_free(write);if(fd<0)return NULL;emit(d,CB_STORAGE_WRITE,0,0,NULL,fd);return boolean(1);
    }
    if(op==12&&argc==3&&n){if(insert_html(d,n,argv[1],argv[2]))return NULL;refresh_controls(d);if(p->focus&&!attached(p->focus))p->focus=NULL;return boolean(1);}
    if(op==13&&argc==2&&n&&n->tag[0]!='#')return boolean(matches_list(n,argv[1]));
    if(op==14&&argc==1){
        if(!strcmp(argv[0],"userAgent"))return quote(p->user_agent[0]?p->user_agent:"cube-browser/" CB_VERSION_SERIES);
        if(!strcmp(argv[0],"appVersion"))return quote(CB_VERSION);
        if(!strcmp(argv[0],"language")){
            const char *al=p->accept_language[0]?p->accept_language:"en-US";
            size_t len=strcspn(al,",;");
            char lang[64];if(len>=sizeof lang)len=sizeof lang-1;
            memcpy(lang,al,len);lang[len]=0;return quote(*lang?lang:"en-US");
        }
        if(!strcmp(argv[0],"allowNav"))return boolean(p->js_allow_navigation);
        if(!strcmp(argv[0],"origin")){char origin[320];return quote(cb_origin_header(p->base,origin)?"null":origin);}
        if(!strcmp(argv[0],"viewport"))return g_strdup_printf("[%.6f,%.6f,%.6f]",p->width/p->zoom,p->viewport_height/p->zoom,d->scroll/p->zoom);
        if(!strcmp(argv[0],"time"))return g_strdup_printf("%.6f",(now()-d->created)*1000);
        if(!strcmp(argv[0],"currentScript"))return number(d->current_script);
        if(!strcmp(argv[0],"height"))return g_strdup_printf("%.6f",p->height/p->zoom);
    }
    if(op==15&&argc==1&&n){
        if(d->geometry_dirty){cb_page_layout(p,p->width,p->zoom);d->geometry_dirty=0;}
        if(!attached(n)||!n->laid_out)return g_strdup("[0,0,0,0,false,false]");
        return g_strdup_printf("[%.6f,%.6f,%.6f,%.6f,%s,true]",n->x/p->zoom,(n->y-d->scroll)/p->zoom,n->w/p->zoom,n->h/p->zoom,n->clipped_out?"false":"true");
    }
    if(op==16&&argc==1&&strlen(argv[0])<=MEDIA_QUERY_LIMIT){struct cb_media_env env=cb_engine_media_environment(p);return boolean(cb_media_matches(argv[0],&env));}
    if(op==17&&argc==0){d->dirty=1;return boolean(1);}
    if(op==22&&argc==0){
        GUri *uri=g_uri_parse(p->base,G_URI_FLAGS_ENCODED|G_URI_FLAGS_PARSE_RELAXED,NULL);if(!uri)return NULL;
        const char *scheme=g_uri_get_scheme(uri),*hostname=g_uri_get_host(uri);int port=g_uri_get_port(uri);
        if((port==80&&scheme&&!strcmp(scheme,"http"))||(port==443&&scheme&&!strcmp(scheme,"https")))port=-1;
        char *protocol=g_strconcat(scheme?scheme:"",":",NULL),*hostpart=hostname&&strchr(hostname,':')?g_strdup_printf("[%s]",hostname):g_strdup(hostname?hostname:"");
        char *host=port<0?g_strdup(hostpart):g_strdup_printf("%s:%d",hostpart,port),*porttext=port<0?g_strdup(""):g_strdup_printf("%d",port);
        const char *query=g_uri_get_query(uri),*fragment=g_uri_get_fragment(uri),*path=g_uri_get_path(uri);
        char *search=query&&*query?g_strconcat("?",query,NULL):g_strdup(""),*hash=fragment&&*fragment?g_strconcat("#",fragment,NULL):g_strdup("");
        char origin[320];GString *out=g_string_new("{");css_pair(out,"href",p->base);css_pair(out,"protocol",protocol);
        css_pair(out,"origin",cb_origin_header(p->base,origin)?"null":origin);css_pair(out,"hostname",hostpart);css_pair(out,"host",host);css_pair(out,"port",porttext);
        css_pair(out,"pathname",path&&*path?path:"/");css_pair(out,"search",search);css_pair(out,"hash",hash);g_string_append_c(out,'}');
        g_free(protocol);g_free(hostpart);g_free(host);g_free(porttext);g_free(search);g_free(hash);g_uri_unref(uri);return g_string_free(out,FALSE);
    }
    if(op==20&&argc==3&&n){
        struct node *child=node(d,argv[1]),*old=node(d,argv[2]);
        if(!child||!old||old->parent!=n||n->text||child==p->root)return NULL;
        if(child==old)return number(old->uid);
        unsigned depth=0;for(struct node *at=n;at;at=at->parent){if(at==child)return NULL;depth++;}
        if(depth+subtree_depth(child)>DEPTH_LIMIT)return NULL;
        append(n,child,old);detach(old);refresh_controls(d);if(p->focus&&!attached(p->focus))p->focus=NULL;
        d->dirty=d->geometry_dirty=1;return number(old->uid);
    }
    if(op==21&&argc==2&&n&&n!=p->root){
        int deep=!strcmp(argv[1],"true");size_t count=0,bytes=0;clone_cost(n,deep,&count,&bytes);
        if(count>NODE_LIMIT-p->node_count||bytes>4*TEXT_LIMIT-d->text_bytes)return NULL;
        struct node *made=clone_node(p,n,deep);d->text_bytes+=bytes;return number(made->uid);
    }
    if(op==19&&argc==1&&n)return computed_style(d,n);
    if(op==18&&argc==1){
        char *end;unsigned long id=strtoul(argv[0],&end,10);if(!*argv[0]||*end||!id||id>UINT32_MAX)return NULL;
        for(unsigned i=0;i<d->fetch_count;i++)if(d->fetches[i]==id){d->fetches[i]=d->fetches[--d->fetch_count];emit(d,CB_WEB_CANCEL,(unsigned)id,0,NULL,-1);return boolean(1);}
        return boolean(0);
    }
    if(op==23&&argc>=1){
        if(!p->js_cookies||!cb_engine_remote_url(p->base)||cb_policy_opaque(p->policy))return quote("");
        if(!strcmp(argv[0],"get"))return quote(p->initial_cookies);
        if(!strcmp(argv[0],"set")&&argc==2&&strlen(argv[1])<4096){
            emit(d,CB_COOKIE_WRITE,0,0,argv[1],-1);
            /* Optimistically merge name=value into initial_cookies snapshot. */
            const char *semi=strchr(argv[1],';');size_t plen=semi?(size_t)(semi-argv[1]):strlen(argv[1]);
            const char *eq=memchr(argv[1],'=',plen);
            if(eq&&eq>argv[1]&&plen<3840){
                char pair[3840];memcpy(pair,argv[1],plen);pair[plen]=0;
                if(!*p->initial_cookies)g_strlcpy(p->initial_cookies,pair,sizeof p->initial_cookies);
                else if(strlen(p->initial_cookies)+plen+3<sizeof p->initial_cookies){
                    g_strlcat(p->initial_cookies,"; ",sizeof p->initial_cookies);
                    g_strlcat(p->initial_cookies,pair,sizeof p->initial_cookies);
                }
            }
            return boolean(1);
        }
        return NULL;
    }
    if(op==24&&argc==1){
        unsigned long count=strtoul(argv[0],NULL,10);if(!count||count>65536)return NULL;
        unsigned char *buf=g_malloc(count);
        if(getrandom(buf,count,0)!=(ssize_t)count){g_free(buf);return NULL;}
        GString *out=g_string_new("[");
        for(unsigned long i=0;i<count;i++)g_string_append_printf(out,"%s%u",i?",":"",buf[i]);
        g_string_append_c(out,']');g_free(buf);return g_string_free(out,FALSE);
    }
    if(op==25&&argc==7){
        unsigned id=(unsigned)strtoul(argv[0],NULL,10);char target[4096];
        if(d->fetch_count>=32||cb_url_resolve(p->base,argv[1],target))return NULL;
        struct cb_web_fetch_req *req=g_new0(struct cb_web_fetch_req,1);
        req->version=1;req->id=id;req->credentials=!strcmp(argv[2],"omit")?0:1;
        g_strlcpy(req->method,argv[3],sizeof req->method);
        g_strlcpy(req->url,target,sizeof req->url);
        g_strlcpy(req->content_type,argv[4],sizeof req->content_type);
        g_strlcpy(req->extra_headers,argv[5],sizeof req->extra_headers);
        size_t blen=strlen(argv[6]);if(blen>16384){g_free(req);return NULL;}
        memcpy(req->body,argv[6],blen+1);req->body_len=(uint32_t)blen;
        int fd=cb_document_fd((const char *)req,sizeof *req);g_free(req);
        if(fd<0)return NULL;
        d->fetches[d->fetch_count++]=id;
        emit(d,CB_WEB_FETCH_BODY,id,0,NULL,fd);
        return boolean(1);
    }
    if(op==26&&argc==2&&n){
        if(!strcmp(argv[1],"focus")){if(attached(n)&&n->tag[0]!='#'){p->focus=n;d->dirty=1;}}
        else if(!strcmp(argv[1],"blur")){if(p->focus==n){p->focus=NULL;d->dirty=1;}}
        return boolean(1);
    }
    if(op==27&&argc==1&&n){
        GString *out=g_string_new("[");unsigned c=0;
        if(n->attrs){GList *keys=g_hash_table_get_keys(n->attrs);keys=g_list_sort(keys,(GCompareFunc)strcmp);
            for(GList *at=keys;at;at=at->next){char *q=quote(at->data);g_string_append_printf(out,"%s%s",c++?",":"",q);g_free(q);}
            g_list_free(keys);}
        g_string_append_c(out,']');return g_string_free(out,FALSE);
    }
    if(op==28&&argc==1){
        char target[4096];
        if(cb_url_resolve(p->base,argv[0],target)||!cb_same_origin(p->base,target))return NULL;
        g_free(p->base);p->base=g_strdup(target);return boolean(1);
    }
    if(op==29&&argc==1){
        if(!p->js_allow_navigation)return NULL;
        char target[4096];
        if(cb_url_resolve(p->base,argv[0],target))return NULL;
        emit(d,CB_NAVIGATE_SCRIPT,0,0,target,-1);return boolean(1);
    }
    if(op==30&&argc==1){
        struct node *box=cb_engine_new_node(p,NULL,"div");
        if(!box)return NULL;
        if(insert_html(d,box,"replace",argv[0]))return NULL;
        return number(box->uid);
    }
    return NULL;
}
static int dispatch(struct cb_dom *d,struct node *n,const char *type,const char *key){
    if(!d||!n||cb_js_failed(d->js))return 0;
    /* Evaluate HTML inline event attribute (e.g. onclick="...") if enabled and CSP permits. */
    if(d->page->js_inline_handlers&&n->attrs&&attached(n)&&
       (!d->page->csp_enabled||!cb_engine_remote_url(d->page->base)||cb_policy_allows(d->page->policy,d->page->base,d->page->base,CB_POLICY_SCRIPT,1))){
        char attr[32];snprintf(attr,sizeof attr,"on%.28s",type);
        const char *code=g_hash_table_lookup(n->attrs,attr);
        if(code&&*code){
            char *qcode=quote(code);
            char *args=g_strdup_printf("[%u,%s]",n->uid,qcode);g_free(qcode);
            char *res=NULL;
            int rc=cb_js_call(d->js,"__cubeInlineAttr",args,&res);
            g_free(args);int cancelled=!rc&&res&&!strcmp(res,"false");free(res);cb_js_jobs(d->js);
            if(cancelled)return 1;
        }
    }
    char *t=quote(type),*k=quote(key?key:"");char *args=g_strdup_printf("[%u,%s,%s]",n->uid,t,k),*result=NULL;g_free(t);g_free(k);
    int rc=cb_js_call(d->js,"__cubeDispatch",args,&result),cancel=!rc&&result&&!strcmp(result,"false");g_free(args);free(result);cb_js_jobs(d->js);return cancel;
}
static void normalize_document(struct cb_page *p){
    struct node *html=NULL,*body=NULL,*head=NULL;for(struct node *c=p->root->first;c;c=c->next)if(cb_engine_tag_is(c,"html")){html=c;break;}
    if(!html){html=cb_engine_new_node(p,NULL,"html");if(!html)return;while(p->root->first)append(html,p->root->first,NULL);append(p->root,html,NULL);}
    for(struct node *c=html->first;c;c=c->next){if(cb_engine_tag_is(c,"body"))body=c;else if(cb_engine_tag_is(c,"head"))head=c;}
    if(!head)head=cb_engine_new_node(p,html,"head");
    if(!body)body=cb_engine_new_node(p,html,"body");
    if(!body||!head)return;
    for(struct node *c=html->first,*next;c;c=next){next=c->next;if(c==head||c==body)continue;append(cb_engine_in_words("title style meta link",c->tag)?head:body,c,NULL);}p->has_body=1;
}
/* With scripting active, <noscript> content must not render. */
static void hide_noscript(struct node *n,int depth){
    if(!n||depth>256)return;
    if(cb_engine_tag_is(n,"noscript")){n->hidden=1;return;}
    for(struct node *c=n->first;c;c=c->next)hide_noscript(c,depth+1);
}
static struct cb_dom *dom_create(struct cb_page *page,int socket,const char *storage,int allow_eval,int force){
    if(!page||(!force&&!page->script_count))return NULL;
    struct cb_dom *d=g_new0(struct cb_dom,1);d->page=page;d->socket=socket;d->last_state=-1;d->created=now();d->geometry_dirty=d->images_pending=1;normalize_document(page);hide_noscript(page->root,0);refresh_controls(d);
    d->js=cb_js_new((struct cb_js_host){d,host,log_message},allow_eval);if(!d->js){g_free(d);return NULL;}
    cb_js_configure(d->js,(size_t)(page->js_memory_mb>0?page->js_memory_mb:32)*1024u*1024u,
        (page->js_turn_ms>0?page->js_turn_ms:100)/1000.0,(page->js_total_ms>0?page->js_total_ms:2000)/1000.0);
    if(cb_js_eval(d->js,cb_web_bootstrap,strlen(cb_web_bootstrap),"<web APIs>",NULL)||cb_js_call(d->js,"__cubeInit",storage?storage:"[{},{}]",NULL)){cb_dom_free(d);return NULL;}
    if(page->script_overflow)log_message(d,1,"Script count limit exceeded (64 executable scripts per document)");
    cb_dom_resource(d);return d;
}
struct cb_dom *cb_dom_new(struct cb_page *page,int socket,const char *storage,int allow_eval){return dom_create(page,socket,storage,allow_eval,0);}
struct cb_dom *cb_dom_new_forced(struct cb_page *page,int socket,const char *storage,int allow_eval){return dom_create(page,socket,storage,allow_eval,1);}
void cb_dom_eval_repl(struct cb_dom *d,const char *source){
    if(!d||!source||!*source)return;
    if(cb_js_failed(d->js)){log_message(d,2,"JavaScript runtime budget exhausted for this document");return;}
    char *result=NULL;
    if(!cb_js_eval(d->js,source,strlen(source),"<console>",&result)){
        char line[2048];snprintf(line,sizeof line,"<= %.2040s",result?result:"undefined");
        log_message(d,0,line);
        free(result);
    }
    cb_js_jobs(d->js);
    if(d->dirty){emit(d,CB_WEB_DIRTY,0,0,NULL,-1);d->dirty=0;}
}
void cb_dom_free(struct cb_dom *d){if(d){cb_js_free(d->js);g_free(d);}}
int cb_dom_viewport(struct cb_dom *d,double scroll){
    if(!d||cb_js_failed(d->js))return 0;
    d->scroll=scroll;d->geometry_dirty=0;cb_js_call(d->js,"__cubeViewport","[]",NULL);cb_js_jobs(d->js);
    return d->geometry_dirty;
}
void cb_dom_image_event(struct cb_dom *d,size_t resource,int accepted){
    (void)accepted;
    if(!d)return;
    for(guint i=0;i<d->page->nodes->len;i++){struct node *n=g_ptr_array_index(d->page->nodes,i);
        if(cb_engine_tag_is(n,"img")&&n->resource==resource){n->image_pending=1;d->images_pending=1;}}
}
static void image_events(struct cb_dom *d){
    if(!d->images_pending||cb_js_failed(d->js))return;
    struct {struct node *node;uint32_t generation;} pending[64];unsigned count=0;
    d->images_pending=0;
    for(guint i=0;i<d->page->nodes->len;i++){struct node *n=g_ptr_array_index(d->page->nodes,i);if(!n->image_pending)continue;
        if(count==64){d->images_pending=1;continue;}n->image_pending=0;pending[count].node=n;pending[count++].generation=n->image_generation;}
    for(unsigned i=0;i<count;i++){struct node *n=pending[i].node;uint32_t generation=pending[i].generation;
        if(n->image_generation!=generation||n->image_notified==generation)continue;
        n->image_notified=generation;
        dispatch(d,n,cb_engine_node_image(d->page,n)?"load":"error","");
    }
}
void cb_dom_resource(struct cb_dom *d){
    if(!d||d->loaded||cb_js_failed(d->js))return;
    for(int deferred=0;deferred<2;deferred++)for(size_t i=0;i<d->page->script_count;i++){
        struct page_script *s=&d->page->scripts[i];if(s->done||!!s->defer!=deferred)continue;
        if(s->error){s->done=1;log_message(d,1,s->error);continue;}
        const char *source=s->source,*url=d->page->base;
        if(s->resource!=SIZE_MAX){struct resource *r=&d->page->resources[s->resource];url=r->url;if(d->page->csp_enabled&&!cb_policy_allows(d->page->policy,d->page->base,url,CB_POLICY_SCRIPT,0)){s->done=1;continue;}if(r->failed){s->done=1;continue;}if(!r->loaded)return;source=r->css;}
        else if(cb_engine_remote_url(url)?(d->page->csp_enabled&&!cb_policy_allows(d->page->policy,d->page->base,url,CB_POLICY_SCRIPT,1)):!g_str_has_prefix(url,"file:///")){s->done=1;continue;}
        s->done=1;d->current_script=s->node->uid;if(source)cb_js_eval(d->js,source,strlen(source),url,NULL);d->current_script=0;cb_js_jobs(d->js);if(cb_js_failed(d->js))return;
    }
    d->loaded=1;cb_js_call(d->js,"__cubeLoaded","[]",NULL);cb_js_jobs(d->js);d->dirty=1;
}
void cb_dom_tick(struct cb_dom *d){
    if(!d)return;
    cb_dom_resource(d);
    image_events(d);
    if(!cb_js_failed(d->js))for(unsigned i=0,fired=0;i<d->timer_count&&fired<16;){struct timer t=d->timers[i];if(now()<t.due){i++;continue;}if(t.interval)d->timers[i++].due=now()+t.delay;else d->timers[i]=d->timers[--d->timer_count];
        char args[32];snprintf(args,sizeof args,"[%u]",t.id);cb_js_call(d->js,"__cubeTimer",args,NULL);cb_js_jobs(d->js);fired++;}
    if(d->dirty){emit(d,CB_WEB_DIRTY,0,0,NULL,-1);d->dirty=0;}
    int busy=d->timer_count||d->fetch_count||d->images_pending;int state=busy|(d->loaded?2:0)|(cb_js_failed(d->js)?4:0);
    if(state!=d->last_state){emit(d,CB_WEB_STATE,cb_js_failed(d->js)?0:busy,d->loaded||cb_js_failed(d->js),NULL,-1);d->last_state=state;}
}
void cb_dom_response(struct cb_dom *d,const struct cb_message *m){
    if(!d||m->type!=CB_WEB_RESPONSE)return;
    unsigned at=d->fetch_count;for(unsigned i=0;i<d->fetch_count;i++)if(d->fetches[i]==m->a){at=i;break;}if(at==d->fetch_count)return;
    d->fetches[at]=d->fetches[--d->fetch_count];char *data=NULL;size_t size=0;int valid=m->fd>=0&&!cb_read_document(m->fd,&data,&size)&&size<=1024*1024;
    char *body=valid?quote_body(data,size):NULL;if(!body){valid=0;body=g_strdup("\"\"");}
    char *url=quote(m->text);char *args=g_strdup_printf("[%u,%u,%s,%s]",m->a,valid?m->b:0,body,url);g_free(body);g_free(url);free(data);cb_js_call(d->js,"__cubeFetch",args,NULL);g_free(args);cb_js_jobs(d->js);
}
int cb_dom_interact(struct cb_dom *d,unsigned action,double x,double y,const char *text,struct cb_interaction *out){
    struct cb_page *p=d->page;struct node *target=p->focus,*before=p->focus;d->gesture=1;
    if(action==CB_INTERACT_CLICK){target=NULL;unsigned best=0;
        for(guint i=0;i<p->nodes->len;i++){struct node *n=g_ptr_array_index(p->nodes,i);
            if(n->tag[0]=='#'||!attached(n)||!n->laid_out||n->clipped_out||x<n->x||x>=n->x+n->w||y<n->y||y>=n->y+n->h)continue;
            unsigned depth=0;for(struct node *at=n;at;at=at->parent)depth++;if(depth>=best){best=depth;target=n;}}
        for(size_t i=p->hit_count;i>0;i--){struct hit *hit=&p->hits[i-1];if(x>=hit->x&&x<hit->x+hit->w&&y>=hit->y&&y<hit->y+hit->h){target=(struct node *)hit->node;break;}}
    }

    const char *event=action==CB_INTERACT_CLICK?"click":action==CB_INTERACT_KEY?"keydown":action==CB_INTERACT_TEXT?"beforeinput":NULL;
    if(event&&dispatch(d,target,event,text)){memset(out,0,sizeof *out);out->kind=CB_INTERACTION_UPDATE;out->focus=cb_engine_focus_kind(p->focus);out->y=-1;d->gesture=0;return 0;}
    if(action==CB_INTERACT_KEY&&target&&(!strcmp(text,"enter")||!strcmp(text,"space"))&&
       (target->href||(target->control&&!cb_engine_editable(target->control)))&&dispatch(d,target,"click","")){
        memset(out,0,sizeof *out);out->kind=CB_INTERACTION_UPDATE;out->y=-1;d->gesture=0;return 0;
    }
    int rc=cb_page_interact(p,action,x,y,text,out);
    if(!rc&&(out->kind==CB_INTERACTION_SUBMIT||out->kind==CB_INTERACTION_POST)){
        struct control *c=p->focus?p->focus->control:NULL;
        if(c&&c->form&&dispatch(d,c->form,"submit","")){out->kind=CB_INTERACTION_UPDATE;out->text[0]=out->body[0]=0;}
        else if(c)cb_engine_submit_form(p,c,out);
    }
    if(!rc&&out->kind==CB_INTERACTION_NOTICE&&p->focus&&p->focus->control&&p->focus->control->kind==C_BUTTON){out->kind=CB_INTERACTION_UPDATE;out->text[0]=0;}
    if(before!=p->focus){dispatch(d,before,"blur","");dispatch(d,p->focus,"focus","");}
    if(action==CB_INTERACT_TEXT&&out->kind==CB_INTERACTION_UPDATE){dispatch(d,p->focus,"input",text);}
    if(action==CB_INTERACT_CLICK&&p->focus&&p->focus->control&&(p->focus->control->kind==C_CHECKBOX||p->focus->control->kind==C_RADIO)){dispatch(d,p->focus,"input","");dispatch(d,p->focus,"change","");}
    if(action==CB_INTERACT_KEY)dispatch(d,target,"keyup",text);
    d->gesture=0;return rc;
}
