// D9.1.1v4: single analytic geometry exchange. Unsupported stage opinions must not be discarded.
#include "input-scene3d.hpp"
#include "input-parsers.h"
#include "../format/format.h"
#include "../io/fs_node.hpp"
#include "lib/str.h"
#include <float.h>

namespace {
using namespace lambda;
struct Field {
    const char* type;
    const char* name;
    int width;
    bool patch;
    bool curve;
    bool required;
};
constexpr Field fields[]={
    {"int","uVertexCount",1,true,false,true}, {"int","vVertexCount",1,true,false,true},
    {"int","uOrder",1,true,false,true}, {"int","vOrder",1,true,false,true},
    {"double[]","uKnots",1,true,false,true}, {"double[]","vKnots",1,true,false,true},
    {"double2","uRange",2,true,false,false}, {"double2","vRange",2,true,false,false},
    {"token","uForm",0,true,false,false}, {"token","vForm",0,true,false,false},
    {"int[]","curveVertexCounts",1,false,true,true}, {"int[]","order",1,false,true,true},
    {"double[]","knots",1,false,true,true}, {"double2[]","ranges",2,false,true,false},
    {"point3f[]","points",3,true,true,true}, {"double[]","pointWeights",1,true,true,false},
    {"int[]","trimCurve:counts",1,true,false,false}, {"int[]","trimCurve:orders",1,true,false,false},
    {"int[]","trimCurve:vertexCounts",1,true,false,false}, {"double[]","trimCurve:knots",1,true,false,false},
    {"double2[]","trimCurve:ranges",2,true,false,false}, {"double3[]","trimCurve:points",3,true,false,false}
};
bool sequence(const Field& f) { return strchr(f.type,'[')!=nullptr; }
bool valid_form(const char* s) { return asset_is(s,"open") || asset_is(s,"closed") || asset_is(s,"periodic"); }
bool identifier(const char* s) {
    if (!s || !*s || strlen(s)>120) return false;
    for (const char* p=s;*p;++p) if (!((*p>='a' && *p<='z') || (*p>='A' && *p<='Z') ||
            *p=='_' || (p!=s && *p>='0' && *p<='9'))) return false;
    return true;
}
bool admitted(const Field& f,double x) {
    if (!isfinite(x)) return false;
    if (*f.type=='i') return x>=0 && x<=INT32_MAX && floor(x)==x;
    return *f.type!='p' || fabs(x)<=FLT_MAX;
}

struct Reader {
    SceneAsset& a;
    const char* p;
    const char* end;
    int remaining=4000000;

    void space() {
        while (p<end) {
            if (*p=='#') { while (p<end && *p!='\n') ++p; }
            else if (*p==' ' || *p=='\t' || *p=='\n' || *p=='\r') ++p;
            else break;
        }
    }
    bool take(const char* word) {
        space();
        size_t n=strlen(word);
        if ((size_t)(end-p)<n || memcmp(p,word,n)) return false;
        p+=n;
        return true;
    }
    bool quoted(char* target) {
        if (!take("\"")) return false;
        const char* start=p;
        while (p<end && *p!='"' && *p && p-start<121) ++p;
        if (p==end || *p!='"') return false;
        memcpy(target,start,p-start);
        target[p-start]=0;
        ++p;
        return true;
    }
    bool value(const Field& f,Item& item) {
        if (!f.width) {
            char token[122];
            if (!quoted(token) || !valid_form(token)) return false;
            item=a.symbol(token);
            return true;
        }
        double xyz[3];
        if (f.width>1 && !take("(")) return false;
        for (int i=0;i<f.width;++i) {
            if (i && !take(",")) return false;
            space();
            const char* next=nullptr;
            if (p==end || --remaining<0 || !str_to_double(p,end-p,&xyz[i],&next) || !next ||
                next<=p || next>end || !admitted(f,xyz[i])) return false;
            p=next;
        }
        if (f.width>1 && !take(")")) return false;
        item=f.width>1 ? a.array(xyz,f.width) :
            *f.type=='i' ? a.ctx.builder.createInt((int64_t)xyz[0]) : a.number(xyz[0]);
        return true;
    }
    bool parse() {
        if (end-p<9 || memcmp(p,"#usda 1.0",9)) return false;
        p+=9;
        char root[122]={},name[122]={};
        bool units=false, axis_set=false;
        if (take("(")) {
            while (!take(")")) {
                if (take("defaultPrim")) {
                    if (*root || !take("=") || !quoted(root) || !identifier(root)) return false;
                } else if (take("metersPerUnit")) {
                    if (units) return false;
                    units=true;
                    Item unit;
                    if (!take("=") || !value({"double","",1,false,false,false},unit) ||
                        asset_number(asset_read(unit))<=0) return false;
                    a.attr(a.root,"metersPerUnit",unit);
                } else if (take("upAxis")) {
                    if (axis_set) return false;
                    axis_set=true;
                    char axis[122];
                    if (!take("=") || !quoted(axis) || (strcmp(axis,"Y") && strcmp(axis,"Z"))) return false;
                    a.attr(a.root,"upAxis",a.symbol(axis));
                } else return false;
                take(";");
            }
        }
        if (!take("def")) return false;
        bool patch=take("NurbsPatch");
        if ((!patch && !take("NurbsCurves")) || !quoted(name) || !identifier(name) ||
            (*root && strcmp(root,name)) || !take("{")) return false;
        a.attr(a.root,"type",a.symbol(patch ? "nurbs-patch" : "nurbs-curves"));
        a.attr(a.root,"id",a.text(name));
        unsigned seen=0;
        while (!take("}")) {
            bool uniform=take("uniform");
            const char* start=p;
            const Field* field=nullptr;
            for (auto& f:fields) {
                p=start;
                if ((patch ? f.patch : f.curve) && take(f.type) && take(f.name) && take("=")) { field=&f; break; }
            }
            if (!field || (uniform && field->width)) return false;
            unsigned mask=1u<<(field-fields);
            if (mask&seen) return false;
            seen|=mask;
            Item val;
            if (sequence(*field)) {
                if (!take("[")) return false;
                auto list=a.ctx.builder.array();
                while (!take("]")) {
                    if (!value(*field,val)) return false;
                    list.append(val);
                    if (take("]")) break;
                    if (!take(",")) return false;
                }
                val=list.final();
            } else if (!value(*field,val)) return false;
            a.attr(a.root,field->name,val);
            take(";");
        }
        for (auto& f:fields) if (f.required && (patch ? f.patch : f.curve) && !(seen&(1u<<(&f-fields)))) return false;
        space();
        return p==end;
    }
};

bool write_value(StrBuf* out,const Field& f,ItemReader value) {
    if (f.width==0) {
        if (!valid_form(value.cstring())) return false;
        strbuf_append_format(out,"\"%s\"",value.cstring());
        return true;
    }
    if (f.width>1) {
        if (asset_count(value)!=(size_t)f.width) return false;
        strbuf_append_char(out,'(');
    }
    for (int i=0;i<f.width;++i) {
        if (i) strbuf_append_str(out,", ");
        double d=f.width==1 ? asset_number(value) : asset_component(value,i);
        if (!admitted(f,d)) return false;
        if (*f.type=='i') strbuf_append_format(out,"%d",(int)d);
        else strbuf_append_format(out,"%.17g",d);
    }
    if (f.width>1) strbuf_append_char(out,')');
    return true;
}

bool write_layer(StrBuf* out,ElementReader g) {
    auto type=g.get_attr("type").cstring();
    bool patch=asset_is(type,"nurbs-patch");
    if (!g.hasTag("geometry") || (!patch && !asset_is(type,"nurbs-curves"))) return false;
    const char* name=g.has_attr("id") ? g.get_attr("id").cstring() : "Geometry";
    if (!identifier(name) || g.childCount()) return false;
    int written=1+g.has_attr("id")+g.has_attr("metersPerUnit")+g.has_attr("upAxis");
    strbuf_append_format(out,"#usda 1.0\n(\n    defaultPrim = \"%s\"\n",name);
    if (g.has_attr("metersPerUnit")) {
        double unit=asset_number(g.get_attr("metersPerUnit"));
        if (!(unit>0) || !isfinite(unit)) return false;
        strbuf_append_format(out,"    metersPerUnit = %.17g\n",unit);
    }
    if (g.has_attr("upAxis")) {
        const char* axis=g.get_attr("upAxis").cstring();
        if (!asset_is(axis,"Y") && !asset_is(axis,"Z")) return false;
        strbuf_append_format(out,"    upAxis = \"%s\"\n",axis);
    }
    strbuf_append_format(out,")\n\ndef %s \"%s\"\n{\n",patch ? "NurbsPatch" : "NurbsCurves",name);
    for (auto& f:fields) {
        if (!(patch ? f.patch : f.curve)) continue;
        ItemReader v=g.get_attr(f.name);
        if (v.isNull() && !f.required) continue;
        ++written;
        strbuf_append_format(out,"    %s%s %s = ",f.width ? "" : "uniform ",f.type,f.name);
        if (sequence(f)) {
            if (!v.isArray() || asset_count(v)>786432) return false;
            strbuf_append_char(out,'[');
            for (size_t i=0;i<asset_count(v);++i) {
                if (i) strbuf_append_str(out,", ");
                if (!write_value(out,f,asset_at(v,i)) || out->length>SCENE_ASSET_BUFFER_LIMIT) return false;
            }
            strbuf_append_char(out,']');
        } else if (!write_value(out,f,v)) return false;
        strbuf_append_char(out,'\n');
    }
    if (written!=g.attrCount()) return false; // Preserve unknown fields in Mark instead of silently dropping them.
    strbuf_append_str(out,"}\n");
    return true;
}
} // namespace

void input_nurbs_usd(Input* input,const char* source,size_t length,bool package) {
    lambda::SceneAsset asset(input,"geometry");
    ZipArchive* zip=nullptr;
    ZipError error={};
    if (package) {
        zip=zip_archive_open(source,length,input_zip_limits,nullptr,0,&error);
        const ZipEntry* member=zip && zip->entries->length==2 ? zip_archive_entry(zip,1) : nullptr;
        ByteSpan span={};
        if (!member || member->method!=0 || member->data_offset%64 || member->size>lambda::SCENE_ASSET_BUFFER_LIMIT ||
            (!str_iends_with_const(member->path,strlen(member->path),".usda") &&
             !str_iends_with_const(member->path,strlen(member->path),".usd")) ||
            !zip_entry_bytes(zip,1,&span,&error)) {
            asset.fail("expected a single aligned stored USDA layer in USDZ");
            length=0;
        } else {
            source=(const char*)byte_span_data(&span);
            length=span.length;
        }
    }
    if (!asset.ctx.hasErrors() && (!length || length>lambda::SCENE_ASSET_BUFFER_LIMIT ||
        memchr(source,0,length) || !Reader{asset,source,source+length}.parse()))
        asset.fail("expected a standalone USDA 1.0 NurbsPatch or NurbsCurves definition");
    asset.finish();
    if (zip) zip_archive_release(zip);
}

bool format_nurbs_usd(Item root,bool package,StrBuf* out,const char** error) {
    ItemReader value(root.to_const());
    StrBuf* text=package ? strbuf_new() : out;
    bool ok=text && value.isElement() && write_layer(text,value.asElement());
    if (ok && package) {
        ZipWriteOptions options=zip_default_write_options();
        options.method=0;
        options.align_data_64=true;
        options.deterministic=true;
        ZipError failure={};
        ZipOutputEntry entry={"model.usda",(const uint8_t*)text->str,text->length};
        ArrayList* files=arraylist_new(1);
        ok=files && arraylist_append(files,&entry) && zip_write_entries(files,&options,out,&failure);
        if (files) arraylist_free(files);
    }
    if (package && text) strbuf_free(text);
    if (error) *error=ok ? nullptr : "expected a supported NURBS geometry with a valid USD identifier";
    return ok;
}
