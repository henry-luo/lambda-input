// D10.1.11v2: preserve source syntax independently of editable Scene3D fields.
#include "input-scene3d.hpp"
#include "input-parsers.h"
#include "../format/format.h"
#include "../io/fs_node.hpp"
#include "lib/str.h"
#include <float.h>
#include <ctype.h>

namespace {
using namespace lambda;
constexpr size_t limit = SCENE_ASSET_BUFFER_LIMIT;
bool is(const char* x,const char* y) { return asset_is(x,y); }
bool suffix(const char* x,const char* ext) { return str_iends_with_const(x,strlen(x),ext); }
bool text_layer(const char* x) { return suffix(x,".usd") || suffix(x,".usda"); }
bool resource(const char* x) {
    for (const char* ext : {".usdc",".png",".jpg",".jpeg",".exr",".avif",".m4a",".mp3",".wav"})
        if (suffix(x,ext)) return true;
    return false;
}

// Offsets are Unicode scalar offsets for Lambda slice(). Keep the original layer
// intact so edits need only replace the affected value, even for unknown schemas.
struct Parser {
    SceneAsset& a;
    const char *base,*p,*end,*counted;
    int position=0, budget=4000000;
    bool bad=false;
    int offset() {
        while (counted<p) if (((unsigned char)*counted++ & 0xc0)!=0x80) ++position;
        return position;
    }
    void mark(Item node,const char* key) { a.attr(node,key,a.ctx.builder.createInt(offset())); }
    bool fail(const char* msg) {
        if (!bad) a.ctx.addError("USDA byte %zu: %s",(size_t)(p-base),msg);
        bad=true;
        return false;
    }
    char peek() {
        while (p<end) {
            if (*p=='#' || (end-p>=2 && p[0]=='/' && p[1]=='/')) {
                while (p<end && *p!='\n') ++p;
            } else if (end-p>=2 && p[0]=='/' && p[1]=='*') {
                p+=2;
                while (end-p>=2 && !(p[0]=='*' && p[1]=='/')) ++p;
                if (end-p<2) { fail("unclosed comment"); return 0; }
                p+=2;
            } else if (isspace((unsigned char)*p)) ++p;
            else return *p;
        }
        return 0;
    }
    bool take(char c) { if (peek()!=c) return false; ++p; return true; }
    const char* word(bool type=false) {
        peek();
        const char* start=p;
        while (p<end && (isalnum((unsigned char)*p) || *p=='_' || *p==':' || *p=='.' || (unsigned char)*p>=128)) ++p;
        if (type && end-p>=2 && p[0]=='[' && p[1]==']') p+=2;
        if (start==p || p-start>1024) { fail("expected identifier"); return ""; }
        return a.ctx.builder.createString(start,p-start)->chars;
    }
    const char* quoted() {
        char open=peek(),close=open=='<'?'>':open;
        if (!open || !strchr("\"'@<",open)) { fail("expected quoted value"); return ""; }
        int n=open!='<' && end-p>=3 && p[1]==open && p[2]==open ? 3 : 1;
        p+=n;
        const char* start=p;
        StrBuf* decoded=nullptr;
        while (p<end) {
            if (*p==close && (n==1 || (end-p>=3 && p[1]==close && p[2]==close))) {
                if (decoded) strbuf_append_str_n(decoded,start,p-start);
                const char* s=decoded ? a.ctx.builder.createString(decoded->str,decoded->length)->chars :
                    a.ctx.builder.createString(start,p-start)->chars;
                if (decoded) strbuf_free(decoded);
                p+=n;
                return s;
            }
            if (*p=='\\' && open!='@' && open!='<' && end-p>1) {
                if (!decoded) decoded=strbuf_new();
                strbuf_append_str_n(decoded,start,p-start);
                ++p;
                strbuf_append_char(decoded,*p=='n'?'\n':*p=='t'?'\t':*p=='r'?'\r':*p);
                start=++p;
            } else ++p;
        }
        if (decoded) strbuf_free(decoded);
        fail("unterminated quoted value");
        return "";
    }
    bool number(const char* type,Item& out) {
        const char* start=p;
        while (p<end && !isspace((unsigned char)*p) && !strchr(",;()[]{}#:",*p)) ++p;
        size_t n=p-start;
        if (!n || n>128) return fail("invalid number");
        const char* next=nullptr;
        auto& b=a.ctx.builder;
        if (!strncmp(type,"uint",4) || !strncmp(type,"uchar",5)) {
            uint64_t u=0;
            bool wide=!strncmp(type,"uint64",6);
            if (*start=='-' || !str_to_uint64(start,n,&u,&next) || next!=p ||
                (!wide && u>(type[1]=='c'?255:UINT32_MAX))) return fail("unsigned integer out of range");
            out=wide ? b.createUInt64(u) : Item{.item=type[1]=='c'?u8_to_item(u):u32_to_item(u)};
        } else if (!strncmp(type,"int",3)) {
            int64_t i=0;
            bool wide=!strncmp(type,"int64",5);
            if (!str_to_int64(start,n,&i,&next) || next!=p || (!wide && (i<INT32_MIN || i>INT32_MAX)))
                return fail("signed integer out of range");
            out=wide ? b.createLong(i) : Item{.item=i32_to_item(i)};
        } else {
            double d=0;
            // Unbounded joint limits and force caps use explicit signed infinity.
            bool infinite=(n==3 && !memcmp(start,"inf",3)) ||
                (n==4 && (*start=='+' || *start=='-') && !memcmp(start+1,"inf",3));
            if (infinite) d=*start=='-' ? -INFINITY : INFINITY;
            else if (!str_to_double(start,n,&d,&next) || next!=p || !isfinite(d)) return fail("invalid numeric value");
            size_t len=strcspn(type,"[");
            char last=len?type[len-1]:0;
            if (!strncmp(type,"float",5) || last=='f') {
                if (!infinite && fabs(d)>FLT_MAX) return fail("single precision overflow");
                float component=(float)d;
                out=Item{.item=f32_to_item(component)};
            } else if (!strncmp(type,"half",4) || last=='h') {
                if (!infinite && fabs(d)>65504) return fail("half precision overflow");
                out=Item{.item=f16_to_item(d)};
            } else out=b.createFloat(d);
        }
        return true;
    }
    bool value(const char* type,Item& out,int depth) {
        if (--budget<0 || depth>96) return fail("value limit exceeded");
        char c=peek();
        if (!c || bad) return fail("missing value");
        if (c=='[' || c=='(') {
            ++p;
            char close=c=='['?']':')';
            auto list=a.ctx.builder.array();
            while (!take(close)) {
                Item v=ItemNull;
                if (!value(type,v,depth+1)) return false;
                list.append(v);
                if (take(close)) break;
                if (!take(',')) return fail("expected array separator");
            }
            out=list.final();
        } else if (c=='{' && is(type,"variants")) {
            ++p;
            auto choices=a.ctx.builder.map();
            while (!take('}')) {
                if (!is(word(),"string")) return fail("expected string variant selection");
                const char* name=word();
                if (bad || !take('=')) return fail("expected variant selection");
                choices.put(name,a.text(quoted()));
                take(';');
            }
            out=choices.final();
        } else if (c=='{' && is(type,"relocates")) {
            ++p;
            auto mappings=a.ctx.builder.array();
            while (!take('}')) {
                if (--budget<0 || peek()!='<') return fail("expected source path in relocates");
                Item pair=a.element("relocation");
                a.attr(pair,"from",a.text(quoted()));
                if (!take(':') || peek()!='<') return fail("expected destination path in relocates");
                a.attr(pair,"to",a.text(quoted()));
                mappings.append(pair);
                if (!take(',') && peek()!='}') return fail("expected separator in relocates");
            }
            out=mappings.final();
        } else if (c=='{' && (is(type,"customData") || is(type,"assetInfo") ||
                is(type,"customLayerData") || is(type,"dictionary"))) {
            ++p;
            out=a.element("dictionary");
            while (!take('}')) {
                if (!field(out,false,depth+1)) return false;
                take(';');
            }
        } else if (c=='{') {
            // time samples retain their original text.
            const char* start=p++;
            int nesting=1;
            while (nesting && p<end) {
                char k=peek();
                if (!k) break;
                if (strchr("\"'@<",k)) quoted();
                else { nesting+=(k=='{')-(k=='}'); ++p; }
            }
            if (nesting) return fail("unclosed dictionary");
            out=a.ctx.builder.createStringItem(start,p-start);
        } else if (c=='@' || c=='<') {
            const char* v=quoted();
            if (is(type,"references") || is(type,"payload") || is(type,"subLayers")) {
                out=a.element("arc");
                if (c=='@') a.attr(out,"src",a.text(v));
                if (c=='<' || peek()=='<') a.attr(out,"target",a.text(c=='<'?v:quoted()));
                if (peek()=='(' && !metadata(out,depth+1)) return false;
            } else out=a.text(v);
        } else if (c=='"' || c=='\'') out=a.text(quoted());
        else if (isdigit((unsigned char)c) || c=='-' || c=='+' || c=='.' ||
            (c=='i' && end-p>=3 && !memcmp(p,"inf",3))) return number(type,out);
        else {
            const char* s=word();
            if (is(s,"true") || is(s,"false")) out=a.ctx.builder.createBool(is(s,"true"));
            else if (is(s,"None")) out=a.element("block");
            else out=a.text(s);
        }
        return !bad;
    }
    bool shape(const char* type,ItemReader v,bool array=true) {
        if (v.isElement()) return (array && (v.asElement().hasTag("block") || is(type,"dictionary"))) ||
            fail("unexpected block or dictionary");
        if (array && suffix(type,"[]")) {
            if (!v.isArray()) return fail("expected array value");
            for (size_t i=0;i<asset_count(v);++i)
                if (!shape(type,asset_at(v,i),false)) return false;
            return true;
        }
        if (!strncmp(type,"token",5) || !strncmp(type,"string",6) || !strncmp(type,"asset",5))
            return v.isString() || fail("expected text");
        if (!strncmp(type,"bool",4)) return v.isBool() || fail("expected boolean");
        if (is(type,"rel")) return v.isString() || v.isArray() || fail("expected target");
        if (!strncmp(type,"opaque",6) || !strncmp(type,"group",5)) return fail("declaration only type");
        size_t width=0;
        for (const char* p=type;*p && *p!='[';++p)
            if (*p>='2' && *p<='4') width=*p-'0';
        if (!strncmp(type,"quat",4)) width=4;
        if (strstr(type,"64")) width=0;
        if (!width) return v.isNumber() || fail("expected numeric scalar");
        if (asset_count(v)!=width) return fail("incorrect tuple width");
        bool matrix=!strncmp(type,"matrix",6) || !strncmp(type,"frame",5);
        for (size_t i=0;i<width;++i) {
            auto part=asset_at(v,i);
            if (matrix ? asset_count(part)!=width : !part.isNumber()) return fail("invalid tuple component");
            if (matrix) for (size_t j=0;j<width;++j)
                if (!asset_at(part,j).isNumber()) return fail("invalid matrix component");
        }
        return true;
    }
    bool metadata(Item owner,int depth) {
        if (!take('(')) return true;
        while (!take(')')) {
            if (!field(owner,true,depth+1)) return false;
            take(';'); take(',');
        }
        return !bad;
    }
    bool field(Item owner,bool meta,int depth,const char* first=nullptr) {
        if (depth>96 || --budget<0 || bad) return fail("field limit exceeded");
        Item node=a.element(meta?"meta":"prop");
        const char* type=first;
        if (meta && (peek()=='"' || peek()=='\'')) {
            a.attr(node,"key",a.text("documentation"));
            a.attr(node,"value",a.text(quoted()));
            a.append(owner,node);
            return !bad;
        }
        if (!type) type=word(!meta);
        if (is(type,"prepend") || is(type,"append") || is(type,"delete") || is(type,"add") || is(type,"reorder")) {
            a.attr(node,"op",a.text(type)); type=word(!meta);
        }
        while (!meta && (is(type,"uniform") || is(type,"custom") || is(type,"varying") || is(type,"config"))) {
            a.attr(node,is(type,"custom")?"custom":"variability",a.text(type));
            type=word(true);
        }
        const char* key=meta?type:(peek()=='"' || peek()=='\'' ? quoted() : word());
        if (bad) return false;
        a.attr(node,"key",a.text(key));
        if (!meta) a.attr(node,"dtype",a.text(type));
        if (take('=')) {
            peek();
            mark(node,"begin");
            Item v=ItemNull;
            if (!value(type,v,depth+1)) return false;
            if (!meta && !suffix(key,".connect") && !suffix(key,".timeSamples") &&
                !shape(type,asset_read(v))) return false;
            mark(node,"end");
            a.attr(node,"value",v);
        } else if (meta) return fail("metadata requires a value");
        if (!meta && !metadata(node,depth+1)) return false;
        a.append(owner,node);
        return !bad;
    }
    bool body(Item parent,int depth,bool root=false) {
        if (depth>80) return fail("nesting limit exceeded");
        while (peek() && !bad && (root || *p!='}')) {
            if (--budget<0) return fail("object limit exceeded");
            const char* what=word(true);
            if (bad) return false;
            if (is(what,"def") || is(what,"over") || is(what,"class")) {
                Item spec=a.element("spec");
                a.attr(spec,"kind",a.text(what));
                if (peek()!='"' && peek()!='\'') a.attr(spec,"schema",a.text(word()));
                a.attr(spec,"name",a.text(quoted()));
                if (bad || !metadata(spec,depth+1) || !take('{') || !body(spec,depth+1)) return fail("invalid object");
                a.append(parent,spec);
            } else if (!root && is(what,"variantSet")) {
                const char* set=quoted();
                if (!take('=') || !take('{')) return fail("invalid variant set");
                while (!take('}')) {
                    Item variant=a.element("variant");
                    a.attr(variant,"set",a.text(set));
                    a.attr(variant,"name",a.text(quoted()));
                    if (bad || !metadata(variant,depth+1) || !take('{') || !body(variant,depth+1)) return fail("invalid variant");
                    a.append(parent,variant);
                }
            } else if (root || !field(parent,false,depth+1,what)) return fail("invalid declaration");
            take(';');
        }
        mark(parent,"close");
        return !bad && (root ? p==end : take('}'));
    }
    bool parse(Item layer) {
        if (end-base<9 || memcmp(base,"#usda 1.0",9) || (end-base>9 && !isspace((unsigned char)base[9])) ||
            memchr(base,0,end-base) || !str_utf8_valid(base,end-base)) return fail("expected UTF-8 USDA 1.0 layer");
        a.attr(layer,"source",a.ctx.builder.createStringItem(base,end-base));
        return metadata(layer,0) && body(layer,0,true);
    }
};

bool layer(SceneAsset& a,Item node,const char* bytes,size_t n) {
    if (n>=8 && !memcmp(bytes,"PXR-USDC",8)) return a.fail("Crate layer needs a USDC decoder");
    if (!bytes || !n || n>limit) return a.fail("USD layer size outside limits");
    return Parser{a,bytes,bytes,bytes+n,bytes}.parse(node);
}
bool unpack(SceneAsset& a,ZipArchive* zip) {
    if (!zip || zip->entries->length<2) return a.fail("invalid USDZ archive");
    uint64_t first=UINT64_MAX,total=0;
    const char* root=nullptr;
    for (int i=1;i<zip->entries->length;++i) {
        auto e=zip_archive_entry(zip,i);
        if (e->directory && !e->explicit_directory) continue;
        if (e->directory || e->method || e->data_offset%64 || e->size>limit-total ||
            (!resource(e->path) && !text_layer(e->path))) return a.fail("unsupported or misaligned USDZ member");
        total+=e->size;
        if (e->local_offset<first) { first=e->local_offset; root=e->path; }
        ByteSpan span={};
        ZipError err={};
        if (!zip_entry_bytes(zip,i,&span,&err)) return a.fail("invalid USDZ member data");
        const char* bytes=(const char*)byte_span_data(&span);
        bool text=text_layer(e->path) && !(span.length>=8 && !memcmp(bytes,"PXR-USDC",8));
        Item member=a.element(text?"usdLayer":"resource");
        a.attr(member,"key",a.text(e->path));
        if (text) {
            if (!layer(a,member,bytes,span.length)) return false;
        } else a.attr(member,"data",Item{.item=x2it(a.ctx.builder.createBinary(bytes,span.length))});
        a.append(a.root,member);
    }
    if (!root || (!text_layer(root) && !suffix(root,".usdc"))) return a.fail("USDZ root must be a USD layer");
    a.attr(a.root,"root",a.text(root));
    return true;
}
} // namespace

void input_usd(Input* input,const char* source,size_t length,bool package) {
    lambda::SceneAsset a(input,package?"usdPackage":"usdLayer");
    if (package) {
        ZipError err={};
        ZipArchive* zip=zip_archive_open(source,length,input_zip_limits,nullptr,0,&err);
        unpack(a,zip);
        if (zip) zip_archive_release(zip);
    } else layer(a,a.root,source,length);
    a.finish();
}

// Keep the first physical member fixed even when the remaining names sort before it.
bool format_usd(Item root,bool package,StrBuf* out,const char** error) {
    using namespace lambda;
    auto node=asset_read(root).asElement();
    if (node.hasTag("geometry")) return format_nurbs_usd(root,package,out,error);
    if (error) *error="expected a parsed USD layer or a package with a named root";
    bool multi=node.hasTag("usdPackage");
    if (!multi && !node.hasTag("usdLayer")) return false;
    const char* key=multi?node.get_attr("root").cstring():"model.usda";
    if (!key || (!text_layer(key) && !suffix(key,".usdc"))) return false;
    int count=multi?node.childCount():1;
    if (count<=0 || count>65535) return false;
    lam::ArrayList<ZipOutputEntry> entries;
    if (!entries.reserve(count)) return false;
    int first=-1;
    size_t total=0;
    for (int i=0;i<count;++i) {
        auto child=multi?node.childAt(i).asElement():node;
        ZipOutputEntry e={};
        auto name=child.get_attr("key");
        e.path=multi?name.cstring():key;
        if (!e.path || (multi && strlen(e.path)!=name.item().get_len())) return false;
        if (is(e.path,key)) {
            if (first>=0) return false;
            first=i;
        }
        if (child.hasTag("usdLayer") && text_layer(e.path)) {
            auto source=child.get_attr("source");
            if (!source.isString() || source.item().get_len()<9 || memcmp(source.cstring(),"#usda 1.0",9)) return false;
            e.bytes=(const uint8_t*)source.cstring();
            e.length=source.item().get_len();
        } else if (child.hasTag("resource") && (resource(e.path) || suffix(e.path,".usd"))) {
            auto data=child.get_attr("data");
            if (data.getType()!=LMD_TYPE_BINARY) return false;
            auto bin=data.item().get_binary();
            e.bytes=binary_data(bin);
            e.length=binary_length(bin);
            if ((suffix(e.path,".usd") || suffix(e.path,".usdc")) &&
                (e.length<8 || memcmp(e.bytes,"PXR-USDC",8))) return false;
        } else return false;
        if (e.length>limit-total || !entries.append(e)) return false;
        total+=e.length;
    }
    if (first<0) return false;
    if (!package) {
        if (count!=1 || !text_layer(key) || entries[first].length<9 ||
            memcmp(entries[first].bytes,"#usda 1.0",9)) {
            if (error) *error="select a single text layer explicitly before writing USDA";
            return false;
        }
        strbuf_append_str_n(out,(const char*)entries[first].bytes,entries[first].length);
    } else {
        ZipWriteOptions options=zip_default_write_options();
        options.method=0;
        options.deterministic=true;
        options.align_data_64=true;
        options.root_first=true;
        ArrayList* files=arraylist_new(count);
        bool ok=files && arraylist_append(files,&entries[first]);
        for (int i=0;ok && i<count;++i) if (i!=first) ok=arraylist_append(files,&entries[i]);
        ZipError err={};
        ok=ok && zip_write_entries(files,&options,out,&err);
        if (files) arraylist_free(files);
        if (!ok) return false;
    }
    if (error) *error=nullptr;
    return true;
}
