#include <gtest/gtest.h>
#include "lambda/input/input.hpp"
#include "lambda/input/input-parse-options.h"
#include "lambda/io/security_io.h"
#include "lambda/io/mark_builder.hpp"
#include "lambda/core/mark_reader.hpp"
#include "lib/log.h"
#include "lib/mime-detect.h"
#include "lib/url.h"
#include "lib/strbuf.h"
#include "lib/base64.h"
#include "lib/endian.h"
#include "lib/mem.h"
#include "lib/image.h"
#include "lambda/input/input-scene3d.hpp"
#include "lambda/format/format.h"
#include <zlib.h>

struct ModelMutation { const char *from,*to; };

class ModelInputTest : public ::testing::Test {
protected:
    void SetUp() override { log_init(nullptr); }

    Input* parse(const char* source, const char* type = nullptr,
                 const char* filename = nullptr, size_t length = SIZE_MAX) {
        String* format = nullptr;
        if (type) {
            format = (String*)malloc(sizeof(String) + strlen(type) + 1);
            format->len = strlen(type);
            memcpy(format->chars, type, format->len + 1);
        }
        Url* cwd=get_current_dir();Url* url=filename?url_parse_with_base(filename,cwd):nullptr;url_destroy(cwd);
        Input* input = input_from_source_n(source, length == SIZE_MAX ? strlen(source) : length,
            url, format, nullptr);
        free(format);
        return input;
    }

    template<typename Check> void static_roundtrips(Input* source,Check check) {
        check(source);
        for(bool binary:{false,true}) {
            StrBuf* bytes=strbuf_new();const char* error=nullptr;ASSERT_TRUE(format_gltf_bytes(source->root,binary,bytes,&error))<<error;
            Input* again=parse(bytes->str,"scene3d-asset",binary?"roundtrip.glb":"roundtrip.gltf",bytes->length);strbuf_free(bytes);
            ASSERT_NE(again,nullptr);ASSERT_FALSE(again->parse_failed)<<again->parse_error_message;check(again);
        }
    }
    template<size_t N> void invalid_mutations(const char* source,const ModelMutation (&cases)[N]) {
        for(const auto& c:cases) {
            SCOPED_TRACE(c.from);const char* at=strstr(source,c.from);ASSERT_NE(at,nullptr);
            StrBuf* changed=strbuf_new();strbuf_append_str_n(changed,source,at-source);strbuf_append_str(changed,c.to);strbuf_append_str(changed,at+strlen(c.from));
            Input* bad=parse(changed->str,"scene3d-asset","invalid-material.gltf");strbuf_free(changed);ASSERT_NE(bad,nullptr);EXPECT_TRUE(bad->parse_failed);
        }
    }
    ElementReader parsed(const char* source, const char* type) {
        Input* input = parse(source, type);
        EXPECT_NE(input, nullptr);
        EXPECT_FALSE(input->parse_failed) << (input->parse_error_message ? input->parse_error_message : "");
        return ElementReader(input->root);
    }
};

TEST_F(ModelInputTest, ObjPreservesTopologyStateAndRelativeIndices) {
    ElementReader root = parsed("o My mesh\ng front back\nv 1 2 3\nv 4 5 6 1\n"
        "vt .25 .5\nvn 0 1 0\nusemtl copper\nf -4/1/1 -3//1 -2/1/1 -1//1\n", "obj");
    EXPECT_TRUE(root.hasTag("obj"));
    EXPECT_STREQ(root.childAt(0).asElement().childAt(0).cstring(), "My mesh");
    EXPECT_EQ(root.findChildElement("g").childAt(0).asArray().length(), 2);
    ArrayReader vertex = root.findChildElement("v").childAt(0).asArray();
    EXPECT_EQ(vertex.length(), 3);
    EXPECT_DOUBLE_EQ(vertex.get(2).asFloat(), 3.0);
    ElementReader face = root.findChildElement("f");
    EXPECT_EQ(face.childCount(), 4);
    EXPECT_EQ(face.childAt(0).asMap().get("v").asInt(), -4);
    EXPECT_EQ(face.childAt(0).asMap().get("vt").asInt(), 1);
    EXPECT_TRUE(face.childAt(1).asMap().get("vt").isNull());
    EXPECT_EQ(face.childAt(1).asMap().get("vn").asInt(), 1);
}

TEST_F(ModelInputTest, ObjHandlesBoundedBuffersBomCommentsAndContinuation) {
    char source[] = "\xef\xbb\xbf" "v 1 2 \\\r\n3 # vertex\r\nf 1 2 3";
    Input* input = parse(source, "obj", nullptr, sizeof(source) - 1);
    ASSERT_FALSE(input->parse_failed);
    memset(source, 'x', sizeof(source));
    ElementReader root(input->root);
    EXPECT_DOUBLE_EQ(root.findChildElement("v").childAt(0).asArray().get(2).asFloat(), 3.0);
    EXPECT_EQ(root.findChildElement("f").childCount(), 3);
}

TEST_F(ModelInputTest, ObjFreeFormDefinitionsAndCommandsAreInertData) {
    ElementReader root = parsed("cstype rat bspline\ndeg 3 3\nparm u 0 0 1 1\n"
        "surf 0 1 0 1 1/1/1 2/2/2\ntrim 0 1 2\nend\nmg off\n"
        "csh touch should_never_be_created\ncall library.obj 1\n", "obj");
    EXPECT_STREQ(root.findChildElement("cstype").childAt(0).asArray().get(0).cstring(), "rat");
    EXPECT_STREQ(root.findChildElement("parm").get_attr("axis").cstring(), "u");
    EXPECT_DOUBLE_EQ(root.findChildElement("surf").get_attr("v1").asFloat(), 1.0);
    EXPECT_EQ(root.findChildElement("trim").childAt(0).asMap().get("curve").asInt(), 2);
    EXPECT_STREQ(root.findChildElement("csh").childAt(0).cstring(), "touch should_never_be_created");
}

TEST_F(ModelInputTest, MtlColorsSpectraOptionsAndRepeatedProperties) {
    ElementReader root = parsed("newmtl brushed copper\nKd .8 .4 .2\nKd xyz .2 .3 .4\n"
        "Ks spectral copper.rfl .5\nd -halo .75\nillum 2\nPr .3\n"
        "map_Kd -o -1 .5 -s 2 2 2 -mm 0 1 -clamp on textures/copper grain.png\n", "mtl");
    ElementReader material = root.findChildElement("material");
    EXPECT_STREQ(material.get_attr("name").cstring(), "brushed copper");
    EXPECT_EQ(material.childCount(), 7);
    EXPECT_STREQ(material.childAt(0).asElement().get_attr("space").cstring(), "rgb");
    EXPECT_STREQ(material.childAt(1).asElement().get_attr("space").cstring(), "xyz");
    EXPECT_DOUBLE_EQ(material.findChildElement("Ks").get_attr("factor").asFloat(), .5);
    EXPECT_TRUE(material.findChildElement("d").get_attr("halo").asBool());
    EXPECT_EQ(material.findChildElement("illum").childAt(0).asArray().get(0).asInt(), 2);
    ElementReader texture = material.findChildElement("map_Kd");
    EXPECT_STREQ(texture.get_attr("file").cstring(), "textures/copper grain.png");
    ElementReader options = texture.get_attr("options").asElement();
    EXPECT_EQ(options.childCount(), 4);
    EXPECT_DOUBLE_EQ(options.findChildElement("o").childAt(0).asFloat(), -1.0);
    EXPECT_STREQ(options.findChildElement("clamp").childAt(0).cstring(), "on");
}

TEST_F(ModelInputTest, GltfKeepsJsonAnimationExtensionsAndResourceUris) {
    Input* input = parse(R"({"asset":{"version":"2.0"},"buffers":[{"uri":"mesh.bin","byteLength":12}],
      "images":[{"uri":"data:image/png;base64,AA=="}],"nodes":[{"translation":[0,1,2]}],
      "animations":[{"samplers":[{"input":0,"output":1,"interpolation":"CUBICSPLINE"}],
      "channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]}],
      "extensions":{"CUSTOM":{"enabled":true}},"extras":{"author":"artist"}})", "gltf");
    ASSERT_FALSE(input->parse_failed);
    MapReader root = ItemReader(input->root.to_const()).asMap();
    EXPECT_STREQ(root.get("buffers").asArray().get(0).asMap().get("uri").cstring(), "mesh.bin");
    EXPECT_STREQ(root.get("images").asArray().get(0).asMap().get("uri").cstring(), "data:image/png;base64,AA==");
    EXPECT_STREQ(root.get("animations").asArray().get(0).asMap().get("samplers")
        .asArray().get(0).asMap().get("interpolation").cstring(), "CUBICSPLINE");
    EXPECT_TRUE(root.get("extensions").asMap().get("CUSTOM").asMap().get("enabled").asBool());
}

TEST_F(ModelInputTest, NamesAndUnknownTextureOptionBoundariesArePreserved) {
    ElementReader obj = parsed("g 001 123\nmtllib 456\no Artist's model # comment\n", "obj");
    EXPECT_STREQ(obj.findChildElement("g").childAt(0).asArray().get(0).cstring(), "001");
    EXPECT_STREQ(obj.findChildElement("mtllib").childAt(0).asArray().get(0).cstring(), "456");
    EXPECT_STREQ(obj.findChildElement("o").childAt(0).cstring(), "Artist's model");
    ElementReader mtl = parsed("newmtl x\nmap_Kd -clamp on -vendor 1 2 image.png\n", "mtl");
    ElementReader texture = mtl.findChildElement("material").findChildElement("map_Kd");
    EXPECT_STREQ(texture.get_attr("unparsed").cstring(), "-vendor 1 2 image.png");
    EXPECT_TRUE(texture.get_attr("file").isNull());
}

TEST_F(ModelInputTest, GltfBoundedJsonDecodesEscapesAndKeepsNumericTypes) {
    const char source[] = "\xef\xbb\xbf" R"({"asset":{"version":"2.0"},"name":"A\u0042\uD83C\uDF0D\n","count":4,"values":[-0,0.25,2e3]})" "suffix";
    Input* input = parse(source, "gltf", nullptr, sizeof(source) - 1 - strlen("suffix"));
    ASSERT_FALSE(input->parse_failed);
    MapReader root = ItemReader(input->root.to_const()).asMap();
    EXPECT_STREQ(root.get("name").cstring(), "AB🌍\n");
    EXPECT_TRUE(root.get("count").isInt());
    EXPECT_DOUBLE_EQ(root.get("values").asArray().get(1).asFloat(), .25);
    EXPECT_DOUBLE_EQ(root.get("values").asArray().get(2).asFloat(), 2000.0);
}

TEST_F(ModelInputTest, A3dAssetAndExtensionLinesDoNotMerge) {
    ElementReader root = parsed("3dmodel 1\nM\nL\nA\n\nAssets\none.png\ntwo.png\n\n"
        "Custom\nfirst\nsecond\n\nEnd\n", "a3d");
    ElementReader assets = root.findChildElement("assets");
    EXPECT_EQ(assets.childCount(), 2);
    EXPECT_STREQ(assets.childAt(1).asElement().childAt(0).cstring(), "two.png");
    ElementReader extension = root.findChildElement("chunk");
    EXPECT_EQ(extension.childCount(), 2);
    EXPECT_STREQ(extension.childAt(1).asElement().childAt(0).cstring(), "second");
}

static const char* a3d_model =
    "3dmodel 1.0\nAnimated model\nCC0\nArtist\nTwo lines\nof description\n\n"
    "Preview\npreview.png\n\nTextmap\n.25 .75\n\n"
    "Vertex\n0 0 0 1 #FF102030 0:.25 1:.75\n0 0 0 1 0\n\n"
    "Bones\n0 1 body\n/0 1 head\n//0 1 mouth\n/0 1 arm\n\n"
    "Material copper\nKd #FFB87333\nNs 32\nmap_Kd copper.png\n\n"
    "Mesh body\nuse copper\n0/0/1 1//1 0///1\nuse\npar size\n\n"
    "Shape solid\ngroup 0\ninc 1 0 1\nuse copper\n\n"
    "VoxTypes\n#FF007F00/01/000 default:chest { 1 default:apple 3 default:spoon }\n\n"
    "Voxel terrain\npos -1 0 0\ndim 3 1 1\nlayer\n0 . -\n\n"
    "Labels notes\ncolor #FFFFFFFF\nlang en_US\n0 Origin point\n\n"
    "Action 1000 nod\nframe 0\n0 0 1\nframe 1000\n1 1 0\n\n"
    "Procedural designer\ngenerator.lua\n\nAssets\ncopper.png\n\n"
    "Extra TEST\n00 FF 41\n\nExtension optional\ncustom record # preserved\n\nEnd\n";

TEST_F(ModelInputTest, A3dGeometrySkeletonAndMaterials) {
    ElementReader root = parsed(a3d_model, "a3d");
    EXPECT_TRUE(root.hasTag("a3d"));
    EXPECT_DOUBLE_EQ(root.get_attr("scale").asFloat(), 1.0);
    EXPECT_STREQ(root.get_attr("description").cstring(), "Two lines\nof description");
    ElementReader vertex = root.findChildElement("vertices").childAt(0).asElement();
    EXPECT_EQ(vertex.childAt(0).asArray().length(), 4);
    EXPECT_STREQ(vertex.get_attr("color").cstring(), "#FF102030");
    EXPECT_DOUBLE_EQ(vertex.get_attr("weights").asArray().get(1).asMap().get("weight").asFloat(), .75);
    ElementReader bones = root.findChildElement("bones");
    EXPECT_TRUE(bones.childAt(0).asElement().get_attr("parent").isNull());
    EXPECT_EQ(bones.childAt(2).asElement().get_attr("parent").asInt(), 1);
    EXPECT_EQ(bones.childAt(3).asElement().get_attr("parent").asInt(), 0);
    EXPECT_STREQ(root.findChildElement("material").findChildElement("Kd").childAt(0).cstring(), "#FFB87333");
    ElementReader mesh = root.findChildElement("mesh");
    EXPECT_EQ(mesh.findChildElement("face").childAt(2).asMap().get("maximum").asInt(), 1);
    EXPECT_TRUE(mesh.childAt(2).asElement().childAt(0).isNull());
}

TEST_F(ModelInputTest, A3dVoxelsActionsLabelsAndOpaqueExtensions) {
    ElementReader root = parsed(a3d_model, "a3d");
    ElementReader type = root.findChildElement("voxtypes").childAt(0).asElement();
    EXPECT_EQ(type.get_attr("rotation").asInt(), 1);
    EXPECT_STREQ(type.get_attr("inventory").asArray().get(1).asMap().get("type").cstring(), "default:spoon");
    ArrayReader row = root.findChildElement("voxel").findChildElement("layer").childAt(0).asArray();
    EXPECT_EQ(row.get(1).asInt(), -1);
    EXPECT_EQ(row.get(2).asInt(), -2);
    ElementReader action = root.findChildElement("action");
    EXPECT_EQ(action.get_attr("duration_ms").asInt(), 1000);
    EXPECT_EQ(action.childAt(1).asElement().get_attr("time_ms").asInt(), 1000);
    EXPECT_EQ(action.childAt(1).asElement().childAt(0).asMap().get("bone").asInt(), 1);
    EXPECT_STREQ(root.findChildElement("labels").findChildElement("label").childAt(0).cstring(), "Origin point");
    EXPECT_STREQ(root.findChildElement("procedural").childAt(0).asElement().childAt(0).cstring(), "generator.lua");
    Item payload = root.findChildElement("extra").childAt(0).item();
    ASSERT_EQ(get_type_id(payload), LMD_TYPE_BINARY);
    EXPECT_EQ(binary_length(payload.get_binary()), 3u);
    EXPECT_EQ(memcmp(binary_data(payload.get_binary()), "\x00\xff\x41", 3), 0);
    EXPECT_STREQ(root.findChildElement("chunk").childAt(0).asElement().childAt(0).cstring(), "custom record # preserved");
}

TEST_F(ModelInputTest, FileDetectionRoutesEachTextualFormat) {
    static const struct { const char* path; const char* source; const char* tag; } files[] = {
        {"file:///scene/MESH.OBJ?version=1", "v 0 0 0\n", "obj"},
        {"file:///scene/material.mtl", "newmtl copper\nKd 1 0 0\n", "mtl"},
        {"file:///scene/model.a3d", "3dmodel 1\nModel\nCC0\nMe\n\nEnd\n", "a3d"},
        {"file:///scene/model.gltf", "{\"asset\":{\"version\":\"2.0\"}}", nullptr}
    };
    for (const auto& file : files) {
        SCOPED_TRACE(file.path);
        Input* input = parse(file.source, nullptr, file.path);
        ASSERT_FALSE(input->parse_failed);
        if (file.tag) EXPECT_TRUE(ElementReader(input->root).hasTag(file.tag));
        else EXPECT_TRUE(ItemReader(input->root.to_const()).isMap());
    }
}

TEST_F(ModelInputTest, MimeTypesAndContentDetectionAvoidAmbiguousObjHeuristics) {
    MimeDetector* detector = mime_detector_init();
    EXPECT_STREQ(detect_mime_from_filename(detector, "scene.gltf"), "model/gltf+json");
    EXPECT_STREQ(detect_mime_from_filename(detector, "scene.mtl"), "model/mtl");
    EXPECT_STREQ(detect_mime_from_content(detector, "3dmodel 1\n", 10), "text/x-3d-model");
    EXPECT_STRNE(detect_mime_from_content(detector, "3dmodeljunk", 11), "text/x-3d-model");
    EXPECT_STREQ(mime_extension_from_content_type("model/gltf+json; charset=utf-8"), ".gltf");
    EXPECT_STREQ(mime_extension_from_content_type("model/obj"), ".obj");
    EXPECT_STRNE(detect_mime_from_filename(detector, "model.glb"), "model/gltf+json");
    EXPECT_STRNE(detect_mime_from_filename(detector, "model.m3d"), "text/x-3d-model");
    mime_detector_destroy(detector);
    Input* input = parse("3dmodel 1\nModel\nCC0\nMe\n\nEnd\n");
    EXPECT_TRUE(ElementReader(input->root).hasTag("a3d"));
    EXPECT_TRUE(ItemReader(parse("v 1 2 3\n")->root.to_const()).isString());
}

TEST_F(ModelInputTest, RejectsMalformedObjAndMtlRecords) {
    static const struct { const char* type; const char* source; } bad[] = {
        {"obj", "v 1 2\n"}, {"obj", "vn 1 nope 3\n"}, {"obj", "f 0 1 2\n"},
        {"obj", "f 1/ 2/ 3/\n"}, {"obj", "f 1 2\n"}, {"obj", "v 1 2 3 \\\n"},
        {"mtl", "Kd 1 1 1\n"}, {"mtl", "newmtl\n"}, {"mtl", "newmtl x\nKd spectral\n"},
        {"mtl", "newmtl x\nmap_Kd -mm 1 texture.png\n"},
        {"mtl", "newmtl x\nmap_Kd -clamp on\n"}
    };
    for (const auto& file : bad) {
        SCOPED_TRACE(file.source);
        Input* input = parse(file.source, file.type);
        EXPECT_TRUE(input->parse_failed);
        EXPECT_EQ(get_type_id(input->root), LMD_TYPE_ERROR);
    }
}

TEST_F(ModelInputTest, RejectsMalformedGltfAndIncompleteJson) {
    static const char* bad[] = {
        "[]", "{}", "{\"asset\":{\"version\":2}}", "{\"asset\":{\"version\":\"\"}}",
        "{\"asset\":{\"version\":\"2.0\"}", "{\"asset\":{\"version\":\"2.0\"},",
        "{\"asset\":{\"version\":\"2.0\"},\"nodes\":[", "{\"asset\":{\"version\":\"2.0\"}} {}",
        "{\"asset\":{\"version\":\"2.0\"},\"x\":01}", "{\"asset\":{\"version\":\"2.0\"},\"x\":1.}",
        "{\"asset\":{\"version\":\"2.0\"},\"x\":-.5}",
        R"({"asset":{"version":"2.0"},"x":"\q"})",
        R"({"asset":{"version":"2.0"},"x":"\uZZZZ"})"
    };
    for (const char* source : bad) {
        SCOPED_TRACE(source);
        EXPECT_TRUE(parse(source, "gltf")->parse_failed);
    }
    EXPECT_TRUE(parse("[1", "json")->parse_failed);
    EXPECT_TRUE(parse("{\"a\":1", "json")->parse_failed);
}

TEST_F(ModelInputTest, RejectsMalformedA3dChunks) {
    static const char* chunks[] = {
        "Vertex\n0 0 0 1 0:.2 1:.2\n\nEnd\n",
        "Bones\n//0 0 skipped\n\nEnd\n",
        "Voxel\ndim 2 1 1\nlayer\n0\n\nEnd\n",
        "Action 10 walk\nframe 11\n0 0 0\n\nEnd\n",
        "Action 10 walk\n0 0 0\n\nEnd\n",
        "Extra TEST\n0G\n\nEnd\n", "Extra BAD\n00\n\nEnd\n",
        "Mesh\n-1 0 1\n\nEnd\n", "End\ntrailing\n", "Vertex\n0 0 0 1\n"
    };
    for (const char* chunk : chunks) {
        SCOPED_TRACE(chunk);
        StrBuf* source = strbuf_new();
        strbuf_append_str(source, "3dmodel 1\nModel\nCC0\nArtist\n\n");
        strbuf_append_str(source, chunk);
        EXPECT_TRUE(parse(source->str, "a3d")->parse_failed);
        strbuf_free(source);
    }
    EXPECT_TRUE(parse("3DMO binary", "a3d")->parse_failed);
    EXPECT_TRUE(parse("3dmodel 1\n", "a3d")->parse_failed);
    EXPECT_EQ(parsed("3dmodel 1\nM\nL\nA\n\nExtra VOID\n\nEnd\n", "a3d")
        .findChildElement("extra").childCount(), 0);
}

TEST_F(ModelInputTest, RejectsEmbeddedNulInEveryTextualFormat) {
    static const char* formats[] = {"obj", "mtl", "gltf", "a3d"};
    const char source[] = "v 1 2 3\0v 4 5 6";
    for (const char* format : formats) {
        SCOPED_TRACE(format);
        EXPECT_TRUE(parse(source, format, nullptr, sizeof(source) - 1)->parse_failed);
    }
}

// collect native scene records through groups without depending on exporter nesting depth.
static void model_elements(ElementReader root,const char* tag,lam::ArrayList<ElementReader>* out) {
    if(root.hasTag(tag)) out->append(root);
    for(int64_t i=0;i<root.childCount();i++) if(root.childAt(i).isElement()) model_elements(root.childAt(i).asElement(),tag,out);
}

static Item model_numbers(MarkBuilder& builder,const double* values,size_t count) {
    auto result=builder.array();
    for(size_t i=0;i<count;i++) result.append(builder.createFloat(values[i]));
    return result.final();
}

static Input* load_scene_asset(const char* path,const char* format="scene3d-asset") {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    Url* cwd=get_current_dir();Input* result=input_from_url(b.createString(path),b.createString(format),nullptr,cwd);
    url_destroy(cwd);return result;
}

TEST_F(ModelInputTest, SceneAssetDependenciesHonorInputSecurityClient) {
    const char* source = "mtllib finish.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    Input* owner = InputManager::create_input(nullptr); MarkBuilder builder(owner);
    int attempts = 0;
    SecurityIOClient denied = {}; denied.version = 1; denied.context = &attempts;
    denied.read = [](void* context, const char*, bool, uint64_t, MemCategory, char**, size_t*) {
        ++*(int*)context; SecurityIOResult result = {}; result.decision = SECURITY_DENIED; return result;
    };
    InputParseOptions options = {}; options.io = &denied;
    Url* cwd = get_current_dir();
    Url* url = url_parse_with_base("test/scene3d/assets/pbr/virtual.obj", cwd);
    Input* guarded = input_from_source_n_with_name_parent(source, strlen(source), url,
        builder.createString("scene3d-asset"), nullptr, nullptr, &options);
    url_destroy(cwd);
    ASSERT_NE(guarded, nullptr);
    EXPECT_TRUE(guarded->parse_failed);
    EXPECT_EQ(attempts, 1);
}

TEST_F(ModelInputTest, SceneAssetRemoteDependencyRequiresNetworkAuthority) {
    const char* source = R"({"asset":{"version":"2.0"},"buffers":[{"uri":"http://127.0.0.1:1/data.bin","byteLength":4}]})";
    Input* owner = InputManager::create_input(nullptr); MarkBuilder builder(owner);
    SecurityIOClient guarded_client = {}; guarded_client.version = 1;
    InputParseOptions options = {}; options.io = &guarded_client;
    Url* cwd = get_current_dir(); Url* url = url_parse_with_base("virtual.gltf", cwd); url_destroy(cwd);
    Input* guarded = input_from_source_n_with_name_parent(source, strlen(source), url,
        builder.createString("scene3d-asset"), nullptr, nullptr, &options);
    ASSERT_NE(guarded, nullptr); ASSERT_TRUE(guarded->parse_failed);
    ASSERT_NE(guarded->parse_error_message, nullptr);
    EXPECT_NE(strstr(guarded->parse_error_message, "network authority"), nullptr);
}

static void glb_test_word(StrBuf* out,uint32_t word) {
    for(unsigned i=0;i<4;i++) strbuf_append_char(out,(char)(word>>(i*8)));
}
// consume the JSON and leave the BIN payload for the caller to append.
static StrBuf* glb_test_header(StrBuf* json,unsigned bytes) {
    while(json->length%4) strbuf_append_char(json,' ');
    StrBuf* glb=strbuf_new_cap(28+json->length+bytes+1);
    strbuf_append_str(glb,"glTF");glb_test_word(glb,2);glb_test_word(glb,28+json->length+bytes);
    glb_test_word(glb,json->length);glb_test_word(glb,0x4e4f534a);
    strbuf_append_str_n(glb,json->str,json->length);strbuf_free(json);
    glb_test_word(glb,bytes);glb_test_word(glb,0x004e4942);
    return glb;
}
// `uv_key` names the second attribute, an interleaved float VEC2 holding (0.25, 0.75) at every vertex
static StrBuf* glb_test_model(unsigned vertices,const char* uv_key="TEXCOORD_0") {
    StrBuf* json=strbuf_new();
    strbuf_append_format(json,R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":%u}],
        "bufferViews":[{"buffer":0,"byteLength":%u,"byteStride":20}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":%u,"type":"VEC3"},
        {"bufferView":0,"byteOffset":12,"componentType":5126,"count":%u,"type":"VEC2"}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0,"%s":1}}]}],
        "nodes":[{"mesh":0}],"extras":{"author":"fixture"},
        "extensions":{"TEST_unknown":{"note":"retained"}}})",vertices*20,vertices*20,vertices,vertices,uv_key);
    StrBuf* glb=glb_test_header(json,vertices*20);
    for(unsigned i=0;i<vertices;i++) {
        float values[5]={i%3==1?1.0f:0.0f,i%3==2?1.0f:0.0f,0.0f,0.25f,0.75f};
        for(float value:values) {uint32_t bits;memcpy(&bits,&value,4);glb_test_word(glb,bits);}
    }
    return glb;
}

static StrBuf* quantized_test_model(const char* extension="\"KHR_mesh_quantization\"",
    unsigned normal_type=5120,bool normalize_normal=true,bool signed_uv=false) {
    StrBuf* json=strbuf_new();
    // Three padded vertices: signed-short positions, signed-byte normals, and ushort UVs.
    strbuf_append_format(json,R"({"asset":{"version":"2.0"},"extensionsUsed":[%s],"extensionsRequired":[%s],
        "buffers":[{"byteLength":48,"uri":"data:application/octet-stream;base64,AIAAAAAAAAAAAIAAAAD///9/AAAAAAAAAACAAACAAAAAAP9/AAAAAAAAgAD//wCA"}],
        "bufferViews":[{"buffer":0,"byteLength":48,"byteStride":16}],
        "accessors":[{"bufferView":0,"componentType":5122,"count":3,"type":"VEC3","normalized":true},
        {"bufferView":0,"byteOffset":8,"componentType":%u,"count":3,"type":"VEC3","normalized":%s},
        {"bufferView":0,"byteOffset":12,"componentType":%u,"count":3,"type":"VEC2","normalized":%s}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},
        "targets":[{"POSITION":0,"NORMAL":1}]}],"weights":[0.25]}],
        "nodes":[{"mesh":0,"translation":[10,20,30],"scale":[2,2,2]}]})",
        extension,extension,normal_type,normalize_normal?"true":"false",signed_uv?5122:5123,signed_uv?"false":"true");
    return json;
}

TEST_F(ModelInputTest, SceneAssetQuantizedAttributesPreserveSignedValuesMorphsAndTransforms) {
    StrBuf* source=quantized_test_model();
    Input* input=parse(source->str,"scene3d-asset","quantized.gltf");strbuf_free(source);
    ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto node=ElementReader(input->root).findChildElement("group");
    EXPECT_DOUBLE_EQ(node.get_attr("position").asArray().get(0).asFloat(),10);
    EXPECT_DOUBLE_EQ(node.get_attr("scale").asArray().get(0).asFloat(),2);
    auto geometry=node.findChildElement("mesh").findChildElement("geometry");
    auto positions=geometry.get_attr("positions").asArray(),normals=geometry.get_attr("normals").asArray();
    ASSERT_EQ(positions.length(),9);ASSERT_EQ(normals.length(),9);
    EXPECT_DOUBLE_EQ(positions.get(0).asFloat(),-1);EXPECT_DOUBLE_EQ(positions.get(3).asFloat(),1);
    EXPECT_DOUBLE_EQ(positions.get(7).asFloat(),1);EXPECT_DOUBLE_EQ(normals.get(2).asFloat(),-1);
    EXPECT_DOUBLE_EQ(geometry.get_attr("morph-positions").asArray().get(0).asFloat(),-1);
    EXPECT_DOUBLE_EQ(geometry.get_attr("morph-normals").asArray().get(2).asFloat(),-1);
    auto uv=geometry.get_attr("uvs").asArray();
    EXPECT_DOUBLE_EQ(uv.get(1).asFloat(),0);EXPECT_DOUBLE_EQ(uv.get(2).asFloat(),32768.0/65535);
}

TEST_F(ModelInputTest, SceneAssetQuantizedSignedIntegerUvsRetainTheirRangeAndOrientation) {
    StrBuf* source=quantized_test_model("\"KHR_mesh_quantization\"",5120,true,true);
    Input* input=parse(source->str,"scene3d-asset","quantized-uv.gltf");strbuf_free(source);
    ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto geometry=ElementReader(input->root).findChildElement("group").findChildElement("mesh").findChildElement("geometry");
    auto uv=geometry.get_attr("uvs").asArray();ASSERT_EQ(uv.length(),6);
    EXPECT_DOUBLE_EQ(uv.get(1).asFloat(),2);EXPECT_DOUBLE_EQ(uv.get(2).asFloat(),-32768);
    EXPECT_DOUBLE_EQ(uv.get(4).asFloat(),-1);EXPECT_DOUBLE_EQ(uv.get(5).asFloat(),32769);
}

TEST_F(ModelInputTest, SceneAssetRejectsUndeclaredQuantizationAndInvalidIntegerNormals) {
    struct Case {const char* extension;unsigned normal_type;bool normalized;};
    const Case cases[]={{"",5120,true},{"\"KHR_mesh_quantization\"",5121,true},
        {"\"KHR_mesh_quantization\"",5120,false}};
    for(const auto& c:cases) {
        SCOPED_TRACE(c.normal_type);StrBuf* source=quantized_test_model(c.extension,c.normal_type,c.normalized);
        Input* input=parse(source->str,"scene3d-asset","invalid-quantized.gltf");strbuf_free(source);
        ASSERT_NE(input,nullptr);EXPECT_TRUE(input->parse_failed);
    }
}

TEST_F(ModelInputTest, SceneAssetRejectsUnsignedQuantizedMorphDisplacements) {
    StrBuf* source=quantized_test_model();
    char* type=strstr(source->str,"\"componentType\":5122");ASSERT_NE(type,nullptr);
    type[strlen("\"componentType\":512")]='3';
    Input* input=parse(source->str,"scene3d-asset","unsigned-morph.gltf");strbuf_free(source);
    ASSERT_NE(input,nullptr);ASSERT_TRUE(input->parse_failed);
    EXPECT_NE(strstr(input->parse_error_message,"invalid morph target"),nullptr);
}

TEST_F(ModelInputTest, SceneAssetRejectsMorphTangentsInsteadOfDiscardingThem) {
    StrBuf* source=quantized_test_model();
    ASSERT_NE(strstr(source->str,"\"targets\":[{\"POSITION\":0,\"NORMAL\":1}]"),nullptr);
    ASSERT_TRUE(strbuf_replace_all(source,"\"targets\":[{\"POSITION\":0,\"NORMAL\":1}]",
        "\"targets\":[{\"POSITION\":0,\"NORMAL\":1,\"TANGENT\":0}]"));
    Input* input=parse(source->str,"scene3d-asset","morph-tangent.gltf");strbuf_free(source);
    ASSERT_NE(input,nullptr);ASSERT_TRUE(input->parse_failed);
    EXPECT_NE(strstr(input->parse_error_message,"morph tangent"),nullptr);
}

TEST_F(ModelInputTest, SceneAssetGlbOwnsBinaryGeometryAndPreservesUvOrientation) {
    StrBuf* glb=glb_test_model(3);
    Input* input=parse(glb->str,"scene3d-asset","model.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto geometry=ElementReader(input->root).findChildElement("group").findChildElement("group").findChildElement("mesh").findChildElement("geometry");
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(),9);
    EXPECT_DOUBLE_EQ(geometry.get_attr("positions").asArray().get(3).asFloat(),1);
    EXPECT_DOUBLE_EQ(geometry.get_attr("uvs").asArray().get(1).asFloat(),0.25);
}

TEST_F(ModelInputTest, SceneAssetGlbDecodesBasisTexturesWithAndWithoutFallback) {
    // two 4x4 solid-color blocks with straight alpha, encoded by Basis Universal 2.50.
    struct Fixture {
        const char* data;
        bool required;
        uint8_t left[4], right[4];
    };
    const Fixture fixtures[] = {
        {"q0tUWCAyMLsNChoKAAAAAAEAAAAIAAAABAAAAAAAAAAAAAAAAQAAAAEAAAACAAAAaAAAACwAAACUAAAAJAAAAAAAAA"
         "AAAAAAAAAAAAAAAAC4AAAAAAAAACkAAAAAAAAAIAAAAAAAAAAsAAAAAAAAAAIAKACmAQIAAwMAABAAAAAAAAAAAAB/"
         "AwAAAAAAAAAA/////x8AAABLVFh3cml0ZXIAQmFzaXMgVW5pdmVyc2FsIDIuNTAAACi1L/0gIAEBABceAwgw5uIAAA"
         "AAAAAAAAA3Ihn8PxR4AwAAAAAAAAAA",
         true, {240, 24, 64, 128}, {17, 201, 224, 255}}, // UASTC + Zstandard
        {"q0tUWCAyMLsNChoKAAAAAAEAAAAIAAAABAAAAAAAAAAAAAAAAQAAAAEAAAABAAAAaAAAADwAAACkAAAAJAAAAMgAAAAAAAAAk"
         "QAAAAAAAABZAQAAAAAAAAIAAAAAAAAAAAAAAAAAAAA8AAAAAAAAAAIAOACjAQIAAwMAAAgIAAAAAAAAAAA/AAAAAAAAAAAA"
         "/////0AAPw8AAAAAAAAAAP////8fAAAAS1RYd3JpdGVyAEJhc2lzIFVuaXZlcnNhbCAyLjUwAAAEAAIANQAAAAkAAAArAAAA"
         "AAAAAAAAAAAAAAAAAQAAAAEAAAABAAAAF8CUgAEAAAAQlgDHjgFMDRgAAACEYQ8gGswwgDkBAgAAACDsM4EwBGAKAAAAAAAE"
         "ysKeXB5UVVVV/f///wcAwUQAAAAAAADyX20AmAAAAAAAAEE6AEwACAAAAAAgDgAmAAAAAAAAEEAAIi4=",
         false, {239, 24, 65, 128}, {18, 200, 224, 255}}, // ETC1S + BasisLZ
    };
    for (const auto& fixture : fixtures) {
        SCOPED_TRACE(fixture.required);
        size_t length = 0;
        uint8_t* ktx2 = base64_decode(fixture.data, 0, &length);
        ASSERT_NE(ktx2, nullptr);
        unsigned padded = (unsigned)((length + 3) & ~(size_t)3);
        const char* fallback = R"({"uri":"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNQcEj4DwADBAHAgChw2gAAAABJRU5ErkJggg=="},)";
        StrBuf* json = strbuf_new();
        strbuf_append_format(json, R"({"asset":{"version":"2.0"},"extensionsUsed":["KHR_texture_basisu"],%s
            "buffers":[{"byteLength":%zu}],"bufferViews":[{"buffer":0,"byteLength":%zu}],
            "images":[%s{"bufferView":0,"mimeType":"image/ktx2"}],
            "textures":[{%s"extensions":{"KHR_texture_basisu":{"source":%u}}}],
            "materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}]})",
            fixture.required ? R"("extensionsRequired":["KHR_texture_basisu"],)" : "", length, length,
            fixture.required ? "" : fallback, fixture.required ? "" : R"("source":0,)", fixture.required ? 0 : 1);
        while (json->length % 4) strbuf_append_char(json, ' ');
        StrBuf* glb = strbuf_new();
        strbuf_append_str(glb, "glTF");
        glb_test_word(glb, 2);
        glb_test_word(glb, (uint32_t)(28 + json->length + padded));
        glb_test_word(glb, (uint32_t)json->length);
        glb_test_word(glb, 0x4e4f534a);
        strbuf_append_str_n(glb, json->str, json->length);
        strbuf_free(json);
        glb_test_word(glb, padded);
        glb_test_word(glb, 0x004e4942);
        strbuf_append_str_n(glb, (const char*)ktx2, length);
        while (glb->length % 4) strbuf_append_char(glb, 0);
        mem_free(ktx2);

        Input* input = parse(glb->str, "scene3d-asset", "basis.glb", glb->length);
        strbuf_free(glb);
        ASSERT_NE(input, nullptr);
        ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
        ElementReader texture = ElementReader(input->root).findChildElement("resources").findChildElement("texture");
        const char* uri = texture.get_attr("src").cstring();
        ASSERT_NE(uri, nullptr);
        ASSERT_EQ(strstr(uri, "data:image/ktx2;base64,"), uri);
        uint8_t* bytes = parse_data_uri(uri, nullptr, 0, &length);
        ASSERT_NE(bytes, nullptr);
        ImageSource source = image_source_memory(bytes, length);
        ImageDecoded decoded = {};
        ImageError error = {};
        ImageStatus status = image_decode(nullptr, &source, nullptr, &decoded, &error);
        EXPECT_EQ(status, IMAGE_OK) << error.message;
        EXPECT_EQ(decoded.size, 128u);
        if (decoded.size == 128) {
            EXPECT_EQ(decoded.width, 8u);
            EXPECT_EQ(decoded.height, 4u);
            EXPECT_TRUE(decoded.info.has_alpha);
            EXPECT_EQ(memcmp(decoded.pixels, fixture.left, 4), 0);
            EXPECT_EQ(memcmp(decoded.pixels + 16, fixture.right, 4), 0);
        }
        image_decoded_dispose(&decoded);
        source.length--;
        EXPECT_NE(image_decode(nullptr, &source, nullptr, &decoded, nullptr), IMAGE_OK);
        image_decoded_dispose(&decoded);
        mem_free(bytes);
    }
}

TEST_F(ModelInputTest, SceneAssetKeepsWideSparseMorphStreamsWithinBudget) {
    const char* prefix = R"({"asset":{"version":"2.0"},
        "buffers":[{"byteLength":20,"uri":"data:application/octet-stream;base64,AAABAAIA/z8AAIA+AAAAvwAAQD8="}],
        "bufferViews":[{"buffer":0,"byteLength":6},{"buffer":0,"byteOffset":6,"byteLength":2},
                       {"buffer":0,"byteOffset":8,"byteLength":12}],
        "accessors":[{"componentType":5126,"count":16384,"type":"VEC3"},
                     {"bufferView":0,"componentType":5123,"count":3,"type":"SCALAR"},
                     {"componentType":5126,"count":16384,"type":"VEC3","sparse":{"count":1,
                       "indices":{"bufferView":1,"componentType":5123},"values":{"bufferView":2}}}],
        "nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1,"targets":[)";
    for (unsigned targets : {33u, 86u}) {
        SCOPED_TRACE(targets);
        StrBuf* model = strbuf_create(prefix);
        for (unsigned i = 0; i < targets; i++)
            strbuf_append_str(model, i ? R"(,{"POSITION":2})" : R"({"POSITION":2})");
        strbuf_append_str(model, "]}]}]}");
        Input* input = parse(model->str, "scene3d-asset", "sparse.gltf");
        strbuf_free(model);
        ASSERT_NE(input, nullptr);
        if (targets == 86) {
            ASSERT_TRUE(input->parse_failed);
            EXPECT_NE(strstr(input->parse_error_message, "morph target component budget exceeded"), nullptr);
            continue;
        }
        ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
        lam::ArrayList<ElementReader> meshes;
        model_elements(ElementReader(input->root), "mesh", &meshes);
        ASSERT_EQ(meshes.size(), 1u);
        auto mesh = meshes[0];
        auto geometry = mesh.findChildElement("geometry");
        auto positions = geometry.get_attr("morph-positions").asArray();
        auto normals = geometry.get_attr("morph-normals").asArray();
        int64_t size = (int64_t)targets * 16384 * 3;
        EXPECT_EQ(positions.length(), size);
        EXPECT_EQ(normals.length(), size);
        EXPECT_EQ(mesh.get_attr("morph-weights").asArray().length(), targets);
        EXPECT_DOUBLE_EQ(positions.get(size - 4).asFloat(), 0);
        EXPECT_DOUBLE_EQ(positions.get(size - 3).asFloat(), .25);
        EXPECT_DOUBLE_EQ(positions.get(size - 2).asFloat(), -.5);
        EXPECT_DOUBLE_EQ(positions.get(size - 1).asFloat(), .75);
        EXPECT_DOUBLE_EQ(normals.get(size - 1).asFloat(), 0);
    }
}

TEST_F(ModelInputTest, GlbDocumentRetainsJsonAndOrderedInputOwnedChunks) {
    StrBuf* glb=glb_test_model(3);
    glb_test_word(glb,4);glb_test_word(glb,0x12345678);
    strbuf_append_str_n(glb,"test",4);
    glb_test_word(glb,0);glb_test_word(glb,0x12345679);
    uint32_t length=(uint32_t)glb->length;
    for(unsigned i=0;i<4;i++) glb->str[8+i]=(char)(length>>(8*i));
    Input* input=parse(glb->str,"glb-document","model.glb",glb->length);
    // source bytes may be released as soon as the input has been built.
    memset(glb->str,0,glb->length);
    strbuf_free(glb);
    ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    ElementReader document(input->root);ASSERT_TRUE(document.hasTag("glb-document"));
    MapReader json=document.get_attr("json").asMap();
    EXPECT_STREQ(json.get("asset").asMap().get("version").cstring(),"2.0");
    EXPECT_STREQ(json.get("extras").asMap().get("author").cstring(),"fixture");
    EXPECT_STREQ(json.get("extensions").asMap().get("TEST_unknown").asMap().get("note").cstring(),"retained");
    ASSERT_EQ(document.childCount(),3);
    ElementReader bin=document.childAt(0).asElement(),extra=document.childAt(1).asElement();
    EXPECT_EQ(bin.get_attr("kind").asInt(),0x004e4942);
    Item bytes=bin.get_attr("data").item();ASSERT_EQ(get_type_id(bytes),LMD_TYPE_BINARY);
    EXPECT_EQ(binary_length(bytes.get_binary()),60u);
    EXPECT_EQ(extra.get_attr("kind").asInt(),0x12345678);
    bytes=extra.get_attr("data").item();ASSERT_EQ(get_type_id(bytes),LMD_TYPE_BINARY);
    ASSERT_EQ(binary_length(bytes.get_binary()),4u);
    EXPECT_EQ(memcmp(binary_data(bytes.get_binary()),"test",4),0);
    ElementReader empty=document.childAt(2).asElement();
    EXPECT_EQ(empty.get_attr("kind").asInt(),0x12345679);
    EXPECT_TRUE(empty.get_attr("data").isNull());
    StrBuf* serialized=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(input->root,true,serialized,&reason)) << (reason?reason:"");
    Input* roundtrip=parse(serialized->str,"glb-document","retained.glb",serialized->length);
    strbuf_free(serialized);
    ASSERT_NE(roundtrip,nullptr);ASSERT_FALSE(roundtrip->parse_failed)<<roundtrip->parse_error_message;
    ElementReader retained(roundtrip->root);
    EXPECT_STREQ(retained.get_attr("json").asMap().get("extensions").asMap().get("TEST_unknown").asMap().get("note").cstring(),"retained");
    ASSERT_EQ(retained.childCount(),3);
    Item opaque=retained.childAt(1).asElement().get_attr("data").item();
    ASSERT_EQ(get_type_id(opaque),LMD_TYPE_BINARY);
    EXPECT_EQ(binary_length(opaque.get_binary()),4u);
    EXPECT_EQ(memcmp(binary_data(opaque.get_binary()),"test",4),0);
    EXPECT_TRUE(retained.childAt(2).asElement().get_attr("data").isNull());
}

TEST_F(ModelInputTest, GlbDocumentExportRejectsInvalidEdits) {
    Input* source=parse("{\"asset\":{\"version\":\"2.0\"},\"extras\":{\"note\":\"edited\",\"integer\":123456789012345678901234567890}}","json");
    ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed);
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    auto reject=[&](Item document,const char* expected) {
        StrBuf* out=strbuf_new();const char* reason=nullptr;
        EXPECT_FALSE(format_gltf_bytes(document,true,out,&reason));ASSERT_NE(reason,nullptr);
        EXPECT_NE(strstr(reason,expected),nullptr);EXPECT_EQ(out->length,0u);strbuf_free(out);
    };
    Item misaligned=b.element("chunk").attr("kind",1).attr("data",Item{.item=x2it(b.createBinary("abc",3))}).final();
    reject(b.element("glb-document").attr("json",source->root).child(misaligned).final(),"chunk size");
    Item bin=b.element("chunk").attr("kind",0x004e4942).final();
    reject(b.element("glb-document").attr("json",source->root).child(bin).child(bin).final(),"duplicate GLB BIN");
    Item unknown=b.element("chunk").attr("kind",1).final();
    reject(b.element("glb-document").attr("json",source->root).child(unknown).child(bin).final(),"BIN must be the second");
    Item json_chunk=b.element("chunk").attr("kind",0x4e4f534a).final();
    reject(b.element("glb-document").attr("json",source->root).child(json_chunk).final(),"chunk kind");
    reject(b.element("glb-document").attr("json",b.createString("not an object")).final(),"JSON-compatible");
    Item document=b.element("glb-document").attr("json",source->root).final();
    StrBuf* out=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(document,true,out,&reason));
    EXPECT_NE(strstr(out->str+20,"123456789012345678901234567890"),nullptr);
    Input* again=parse(out->str,"glb-document","edited.glb",out->length);strbuf_free(out);
    ASSERT_NE(again,nullptr);ASSERT_FALSE(again->parse_failed);
    EXPECT_STREQ(ElementReader(again->root).get_attr("json").asMap().get("extras").asMap().get("note").cstring(),"edited");
}

TEST_F(ModelInputTest, SceneAssetGlbRejectsCorruptContainers) {
    StrBuf* glb=glb_test_model(3);
    uint32_t json_size=(uint8_t)glb->str[12]|((uint32_t)(uint8_t)glb->str[13]<<8)|
        ((uint32_t)(uint8_t)glb->str[14]<<16)|((uint32_t)(uint8_t)glb->str[15]<<24);
    size_t binary_offset=20+json_size;
    StrBuf* reordered=strbuf_new();strbuf_append_str_n(reordered,glb->str,binary_offset);
    glb_test_word(reordered,0);glb_test_word(reordered,0x12345678);
    strbuf_append_str_n(reordered,glb->str+binary_offset,glb->length-binary_offset);
    uint32_t reordered_size=(uint32_t)reordered->length;
    for(unsigned i=0;i<4;i++) reordered->str[8+i]=(char)(reordered_size>>(8*i));
    for(const char* type:{"scene3d-asset","glb-document"}) {
        Input* invalid=parse(reordered->str,type,"reordered.glb",reordered->length);
        ASSERT_NE(invalid,nullptr);EXPECT_TRUE(invalid->parse_failed);
    }
    strbuf_free(reordered);
    const unsigned offsets[]={0,4,8,12,16};
    for(unsigned offset:offsets) {
        SCOPED_TRACE(offset);char saved=glb->str[offset];glb->str[offset]^=1;
        for(const char* type:{"scene3d-asset","glb-document"}) {
            Input* input=parse(glb->str,type,"model.glb",glb->length);
            ASSERT_NE(input,nullptr);EXPECT_TRUE(input->parse_failed);
        }
        glb->str[offset]=saved;
    }
    Input* truncated=parse(glb->str,"scene3d-asset","model.glb",glb->length-1);
    ASSERT_NE(truncated,nullptr);EXPECT_TRUE(truncated->parse_failed);
    char* version=strstr(glb->str+20,"\"version\":\"2.0\"");ASSERT_NE(version,nullptr);
    version[strlen("\"version\":\"")]='1';
    for(const char* type:{"scene3d-asset","glb-document"}) {
        Input* input=parse(glb->str,type,"model.glb",glb->length);
        ASSERT_NE(input,nullptr);EXPECT_TRUE(input->parse_failed);
    }
    strbuf_free(glb);
}

// SH9: a static primitive's `_NAME` attribute becomes the shader stream NAME, without the UV flip
TEST_F(ModelInputTest, SceneAssetKeepsApplicationAttributesAsShaderStreams) {
    StrBuf* glb=glb_test_model(3,"_glowUV");
    Input* input=parse(glb->str,"scene3d-asset","attribute.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    // the glTF writer restores the `_glowUV` semantic, so both export forms read back the same stream
    static_roundtrips(input,[](Input* model) {
        // a re-imported node keeps its primitive group, so the geometry sits deeper than in the GLB
        ElementReader geometry=ElementReader(model->root);
        while(geometry.isValid()&&strcmp(geometry.tagName(),"geometry")) {
            ElementReader next;
            for(int64_t i=0;i<geometry.childCount()&&!next.isValid();i++)
                if(geometry.childAt(i).isElement()&&strcmp(geometry.childAt(i).asElement().tagName(),"resources"))
                    next=geometry.childAt(i).asElement();
            geometry=next;
        }
        ASSERT_TRUE(geometry.isValid());
        EXPECT_TRUE(geometry.get_attr("uvs").isNull());
        auto glow=geometry.get_attr("attributes").asMap().get("glowUV").asArray();ASSERT_EQ(glow.length(),6);
        EXPECT_DOUBLE_EQ(glow.get(0).asFloat(),0.25);EXPECT_DOUBLE_EQ(glow.get(5).asFloat(),0.75);
    });
    ElementReader geometry;
    // a name that is no GLSL identifier stays ignored, as every application attribute was before
    glb=glb_test_model(3,"_glow-uv");
    input=parse(glb->str,"scene3d-asset","ignored.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    geometry=ElementReader(input->root).findChildElement("group").findChildElement("group")
        .findChildElement("mesh").findChildElement("geometry");
    EXPECT_TRUE(geometry.get_attr("attributes").isNull());
}

TEST_F(ModelInputTest, SceneAssetPartitionsApplicationAttributesWithTheirVertices) {
    const unsigned vertices=262146;StrBuf* glb=glb_test_model(vertices,"_glowUV");
    Input* input=parse(glb->str,"scene3d-asset","large-attribute.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto group=ElementReader(input->root).findChildElement("group").findChildElement("group");
    ASSERT_EQ(group.childCount(),2);
    for(int64_t i=0;i<group.childCount();i++) {
        auto geometry=group.childAt(i).asElement().findChildElement("geometry");
        auto positions=geometry.get_attr("positions").asArray();
        auto glow=geometry.get_attr("attributes").asMap().get("glowUV").asArray();
        EXPECT_EQ(glow.length(),positions.length()/3*2);EXPECT_DOUBLE_EQ(glow.get(glow.length()-1).asFloat(),0.75);
    }
}

TEST_F(ModelInputTest, SceneAssetDropsZeroAreaFacesAndTheirOrphanedVertices) {
    StrBuf* glb=glb_test_model(6);
    // The second triangle consists of three coincident positions, with independent UVs.
    size_t last=glb->length-60;
    for(unsigned v=0;v<3;v++) memset(glb->str+last+v*20,0,12);
    Input* input=parse(glb->str,"scene3d-asset","degenerate.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto geometry=ElementReader(input->root).findChildElement("group").findChildElement("group")
        .findChildElement("mesh").findChildElement("geometry");
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(),9);
    EXPECT_EQ(geometry.get_attr("indices").asArray().length(),3);
    EXPECT_EQ(geometry.get_attr("uvs").asArray().length(),6);
}

TEST_F(ModelInputTest, SceneAssetMissingNormalsPreservesOppositeFaces) {
    StrBuf* glb=glb_test_model(6);
    // Reverse the second face: averaging these shared positions would cancel both normals.
    char corner[20];size_t last=glb->length-40;
    memcpy(corner,glb->str+last,20);memcpy(glb->str+last,glb->str+last+20,20);memcpy(glb->str+last+20,corner,20);
    Input* input=parse(glb->str,"scene3d-asset","opposite.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto geometry=ElementReader(input->root).findChildElement("group").findChildElement("group")
        .findChildElement("mesh").findChildElement("geometry");
    auto normals=geometry.get_attr("normals").asArray();ASSERT_EQ(normals.length(),18);
    for(unsigned vertex=0;vertex<6;vertex++) EXPECT_DOUBLE_EQ(normals.get(vertex*3+2).asFloat(),vertex<3?1:-1);
    EXPECT_EQ(geometry.get_attr("indices").asArray().length(),6);
}

TEST_F(ModelInputTest, SceneAssetStreamsLargeLocalGlbWithCheckedViews) {
    // the last index lives above 64 MiB and addresses a vertex above the normal accessor quota.
    const unsigned count=1048577, bytes=lambda::SCENE_ASSET_BUFFER_LIMIT+12;
    StrBuf* json=strbuf_new();
    strbuf_append_format(json,R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":%u}],
        "bufferViews":[{"buffer":0,"byteLength":%u,"byteStride":32},
        {"buffer":0,"byteOffset":%u,"byteLength":12}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":%u,"type":"VEC3"},
        {"bufferView":0,"byteOffset":12,"componentType":5126,"count":%u,"type":"VEC3"},
        {"bufferView":0,"byteOffset":24,"componentType":5126,"count":%u,"type":"VEC2"},
        {"bufferView":1,"componentType":5125,"count":3,"type":"SCALAR"}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"indices":3}]}],
        "nodes":[{"mesh":0}]})",bytes,count*32,bytes-12,count,count,count);
    StrBuf* glb=glb_test_header(json,bytes);
    size_t offset=glb->length;
    strbuf_append_char_n(glb,0,bytes-12);
    glb_test_word(glb,0);glb_test_word(glb,1);glb_test_word(glb,count-1);
    auto bin=(uint8_t*)glb->str+offset;
    write_le32(bin+32,0x3f800000); // x = 1
    write_le32(bin+(count-1)*32+4,0x3f800000);
    for(unsigned i:{0u,1u,count-1}) write_le32(bin+i*32+20,0x3f800000);
    write_le32(bin+(count-1)*32+28,0x3f400000); // v = 0.75
    Input* input=parse(glb->str,"scene3d-asset","dense.glb",glb->length);
    ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto geometry=ElementReader(input->root).findChildElement("group").findChildElement("group")
        .findChildElement("mesh").findChildElement("geometry");
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(),9);
    EXPECT_DOUBLE_EQ(geometry.get_attr("positions").asArray().get(7).asFloat(),1);
    EXPECT_DOUBLE_EQ(geometry.get_attr("normals").asArray().get(8).asFloat(),1);
    EXPECT_DOUBLE_EQ(geometry.get_attr("uvs").asArray().get(5).asFloat(),0.25);
    EXPECT_DOUBLE_EQ(geometry.get_attr("indices").asArray().get(2).asFloat(),2);
    auto reject=[&](const char* url,const char* reason) {
        Input* bad=parse(glb->str,"scene3d-asset",url,glb->length);
        ASSERT_NE(bad,nullptr);ASSERT_TRUE(bad->parse_failed);
        EXPECT_NE(strstr(bad->parse_error_message,reason),nullptr)<<bad->parse_error_message;
    };
    reject("https://example.invalid/dense.glb","64 MiB");
    write_le32(bin+bytes-4,count);
    reject("bad-index.glb","mesh index out of bounds");
    write_le32(bin+bytes-4,count-1);
    write_le32(bin+(count-1)*32+4,0x7fc00000);
    reject("bad-position.glb","non-finite accessor component");
    strbuf_free(glb);
}

TEST_F(ModelInputTest, SceneAssetPartitionsLargeStaticMeshWithoutDroppingTrianglesOrUvs) {
    const unsigned vertices=262146;StrBuf* glb=glb_test_model(vertices);
    Input* input=parse(glb->str,"scene3d-asset","large.glb",glb->length);
    strbuf_free(glb);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto group=ElementReader(input->root).findChildElement("group").findChildElement("group");
    ASSERT_EQ(group.childCount(),2);size_t count=0;
    for(int64_t i=0;i<group.childCount();i++) {
        auto geometry=group.childAt(i).asElement().findChildElement("geometry");
        auto positions=geometry.get_attr("positions").asArray(),uvs=geometry.get_attr("uvs").asArray();
        auto indices=geometry.get_attr("indices").asArray();
        EXPECT_LE(positions.length()/3,262144);EXPECT_EQ(uvs.length(),positions.length()/3*2);
        EXPECT_EQ(indices.length()%3,0);count+=indices.length();
        EXPECT_DOUBLE_EQ(indices.get(indices.length()-1).asFloat(),positions.length()/3-1);
        EXPECT_DOUBLE_EQ(uvs.get(uvs.length()-1).asFloat(),0.25);
    }
    EXPECT_EQ(count,vertices);
}

TEST_F(ModelInputTest, SceneAssetResolvesObjMaterialTextureAndConcaveNegativeCorners) {
    Input* input=load_scene_asset("test/demo/scene3d/assets/loading/concave.obj");ASSERT_NE(input,nullptr);
    ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    ElementReader root(input->root),mesh=root.findChildElement("mesh");
    EXPECT_TRUE(root.hasTag("group"));
    auto geometry=mesh.findChildElement("geometry");
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(),45);
    EXPECT_EQ(geometry.get_attr("normals").asArray().length(),45);
    EXPECT_EQ(geometry.get_attr("uvs").asArray().length(),30);
    auto texture=root.findChildElement("resources").findChildElement("texture");
    ASSERT_NE(texture.get_attr("src").cstring(),nullptr);
    EXPECT_NE(strstr(texture.get_attr("src").cstring(),"/loading/textures/checker.png"),nullptr);
    EXPECT_EQ(strstr(texture.get_attr("src").cstring(),"/../"),nullptr);
}

TEST_F(ModelInputTest, SceneAssetMtlPbrFactorsAndNormalMapOverrideLegacyIllumination) {
    const char* sources[]={
        "newmtl copper\nillum 2\nPr .3\nPm .8\nnorm -bm .7 normal.png\n",
        "newmtl copper\nPr .3\nPm .8\nnorm -bm .7 normal.png\nillum 2\n"
    };
    for(const char* source:sources) {
        Input* input=parse(source,"scene3d-asset","test/scene3d/assets/pbr/virtual.mtl");
        ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
        auto resources=ElementReader(input->root).findChildElement("resources");
        auto material=resources.findChildElement("material");
        EXPECT_STREQ(material.get_attr("type").asSymbol()->chars,"standard");
        EXPECT_DOUBLE_EQ(material.get_attr("roughness").asFloat(),.3);
        EXPECT_DOUBLE_EQ(material.get_attr("metalness").asFloat(),.8);
        EXPECT_DOUBLE_EQ(material.get_attr("normal-scale").asFloat(),.7);
        EXPECT_STREQ(material.get_attr("normal-texture").cstring(),resources.findChildElement("texture").get_attr("id").cstring());
    }
}

TEST_F(ModelInputTest, SceneAssetMtlPacksSeparateLinearMapsAndKeepsMissingChannelsWhite) {
    struct Case { const char* maps;unsigned roughness;unsigned metalness;unsigned wrap;double factor; };
    const Case cases[]={
        {"map_Pr -clamp on checker.png\nmap_Pm -clamp on occlusion.png\n",216,102,33071,1},
        {"map_Pm occlusion.png\n",255,102,10497,1},
        {"map_Pr checker.png\n",216,255,10497,0}
    };
    for(const auto& item:cases) {
        SCOPED_TRACE(item.maps);
        StrBuf* source=strbuf_new();strbuf_append_str(source,"newmtl mapped\n");strbuf_append_str(source,item.maps);
        Input* input=parse(source->str,"scene3d-asset","test/scene3d/assets/pbr/virtual.mtl");strbuf_free(source);
        ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
        auto resources=ElementReader(input->root).findChildElement("resources");
        auto material=resources.findChildElement("material"),texture=resources.findChildElement("texture");
        ASSERT_NE(material.get_attr("metal-rough-texture").cstring(),nullptr);
        EXPECT_STREQ(material.get_attr("metal-rough-texture").cstring(),texture.get_attr("id").cstring());
        EXPECT_DOUBLE_EQ(material.get_attr("metalness").asFloat(),item.factor);
        EXPECT_EQ(texture.get_attr("wrap-s").asFloat(),item.wrap);
        EXPECT_STREQ(texture.get_attr("color-space").asSymbol()->chars,"linear");
        size_t length=0;uint8_t* encoded=parse_data_uri(texture.get_attr("src").cstring(),nullptr,0,&length);ASSERT_NE(encoded,nullptr);
        ImageSource image=image_source_memory(encoded,length);ImageDecoded pixels={};ImageError error={};
        ASSERT_EQ(image_decode(nullptr,&image,nullptr,&pixels,&error),IMAGE_OK)<<error.message;
        ASSERT_EQ(pixels.width,128u);ASSERT_EQ(pixels.height,128u);
        EXPECT_EQ(pixels.pixels[0],255);EXPECT_EQ(pixels.pixels[1],item.roughness);
        EXPECT_EQ(pixels.pixels[2],item.metalness);EXPECT_EQ(pixels.pixels[3],255);
        image_decoded_dispose(&pixels);mem_free(encoded);
    }
}

TEST_F(ModelInputTest, SceneAssetMtlRejectsInvalidPbrFactorsMapsAndIncompatibleSamplers) {
    const char* invalid[]={"Pr -0.1\n","Pm 1.1\n","map_Pr missing.png\n","map_Pr data:image/png;base64,YmFk\n",
        "map_Pr -clamp on checker.png\nmap_Pm -clamp off occlusion.png\n",
        "map_Pr checker.png\nmap_Pm ../../../demo/scene3d/assets/loading/textures/checker.png\n"};
    for(const char* body:invalid) {
        SCOPED_TRACE(body);StrBuf* source=strbuf_new();strbuf_append_str(source,"newmtl bad\n");strbuf_append_str(source,body);
        Input* input=parse(source->str,"scene3d-asset","test/scene3d/assets/pbr/virtual.mtl");strbuf_free(source);
        ASSERT_NE(input,nullptr);EXPECT_TRUE(input->parse_failed);EXPECT_EQ(get_type_id(input->root),LMD_TYPE_ERROR);
    }
}

TEST_F(ModelInputTest, SceneAssetDecodesExternalAndEmbeddedGltfSkinMorphAndCubicTracks) {
    const char* files[]={"test/demo/scene3d/assets/loading/articulated.gltf","test/demo/scene3d/assets/loading/embedded.gltf"};
    for(const char* file:files) {
        SCOPED_TRACE(file);Input* input=load_scene_asset(file);ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
        ElementReader root(input->root),rig=root.findChildElement("skeleton"),bone=rig.findChildElement("bone");
        EXPECT_EQ(bone.get_attr("inverse-bind-matrix").asArray().length(),16);
        EXPECT_NEAR(bone.get_attr("inverse-bind-matrix").asArray().get(12).asFloat(),-.2,1e-6);
        ElementReader node=root.findChildElement("group");
        EXPECT_STREQ(node.get_attr("id").cstring(),"asset-node-0");
        ElementReader mesh=root.childAt(3).asElement().findChildElement("mesh");
        auto geometry=mesh.findChildElement("geometry");
        auto positions=geometry.get_attr("positions").asArray();ASSERT_EQ(positions.length(),24);EXPECT_NEAR(positions.get(0).asFloat(),-.8,1e-6);
        EXPECT_EQ(geometry.get_attr("skin-indices").asArray().get(0).asFloat(),0);
        EXPECT_EQ(geometry.get_attr("skin-indices").asArray().get(16).asFloat(),1);
        EXPECT_EQ(geometry.get_attr("skin-weights").asArray().get(0).asFloat(),1);
        EXPECT_NEAR(geometry.get_attr("morph-positions").asArray().get(18).asFloat(),.5,1e-6);
        auto clip=root.findChildElement("animation-clip");EXPECT_EQ(clip.childCount(),5);
        auto cubic=clip.childAt(2).asElement();EXPECT_EQ(cubic.get_attr("in-tangents").asArray().length(),6);
        EXPECT_EQ(cubic.get_attr("interpolation").getType(),LMD_TYPE_SYMBOL);
        auto texture=root.findChildElement("resources").findChildElement("texture");
        EXPECT_EQ(strncmp(texture.get_attr("src").cstring(),"data:image/png;base64,",22),0);
        EXPECT_STREQ(root.findChildElement("resources").findChildElement("material").get_attr("alpha-mode").cstring(),"opaque");
    }
}

static StrBuf* gltf_channel_quota_model(unsigned channels,unsigned skins) {
    // distinct translation/scale channels share two-key samplers; every joint is also a scene node.
    const float values[]={0,1,0,0,0,1,2,3,1,1,1,2,2,2};StrBuf* bytes=strbuf_new();
    for(float value:values) {uint32_t bits;memcpy(&bits,&value,4);glb_test_word(bytes,bits);}
    char* encoded=base64_encode_alloc(bytes->str,bytes->length,BASE64_STD);strbuf_free(bytes);
    StrBuf* out=strbuf_new();strbuf_append_format(out,R"({"asset":{"version":"2.0"},
        "buffers":[{"byteLength":56,"uri":"data:application/octet-stream;base64,%s"}],
        "bufferViews":[{"buffer":0,"byteLength":8},{"buffer":0,"byteOffset":8,"byteLength":24},
        {"buffer":0,"byteOffset":32,"byteLength":24}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":2,"type":"SCALAR"},
        {"bufferView":1,"componentType":5126,"count":2,"type":"VEC3"},
        {"bufferView":2,"componentType":5126,"count":2,"type":"VEC3"}],"nodes":[{"children":[)",encoded);
    mem_free(encoded);unsigned joints=(channels+1)/2;
    for(unsigned j=1;j<=joints;j++) strbuf_append_format(out,"%s%u",j>1?",":"",j);
    strbuf_append_str(out,"]}");for(unsigned j=0;j<joints;j++) strbuf_append_str(out,",{}");
    strbuf_append_str(out,"],\"scenes\":[{\"nodes\":[0]}],\"skins\":[");
    for(unsigned s=0;s<skins;s++) {
        strbuf_append_format(out,"%s{\"skeleton\":0,\"joints\":[",s?",":"");
        for(unsigned j=1;j<=joints;j++) strbuf_append_format(out,"%s%u",j>1?",":"",j);
        strbuf_append_str(out,"]}");
    }
    strbuf_append_str(out,R"(],"animations":[{"samplers":[{"input":0,"output":1},{"input":0,"output":2}],"channels":[)");
    for(unsigned c=0;c<channels;c++) strbuf_append_format(out,
        "%s{\"sampler\":%u,\"target\":{\"node\":%u,\"path\":\"%s\"}}",c?",":"",c%2,c/2+1,c%2?"scale":"translation");
    strbuf_append_str(out,"]}]}");return out;
}

TEST_F(ModelInputTest, SceneAssetAnimationAuthoredChannelsPreserveExpandedTracks) {
    const struct {unsigned channels,skins;} cases[]={{256,1},{256,3},{319,1},{1024,0}};
    for(const auto& c:cases) {
        SCOPED_TRACE(c.channels);
        SCOPED_TRACE(c.skins);StrBuf* source=gltf_channel_quota_model(c.channels,c.skins);
        Input* input=parse(source->str,"scene3d-asset","channel-fanout.gltf");strbuf_free(source);
        ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
        auto clip=ElementReader(input->root).findChildElement("animation-clip");
        ASSERT_EQ(clip.childCount(),c.channels*(c.skins+1));EXPECT_DOUBLE_EQ(clip.get_attr("duration").asFloat(),1);
        EXPECT_EQ(clip.get_attr("gltf-animation").asInt(),0);
        for(unsigned channel=0;channel<c.channels;channel++) for(unsigned copy=0;copy<=c.skins;copy++) {
            auto track=clip.childAt(channel*(c.skins+1)+copy).asElement();char path[96];
            const char* property=channel%2?"scale":"position";
            if(copy) snprintf(path,sizeof(path),"asset-rig-%u-node-%u.%s",copy-1,channel/2+1,property);
            else snprintf(path,sizeof(path),"asset-node-%u.%s",channel/2+1,property);
            EXPECT_STREQ(track.get_attr("path").cstring(),path);
            EXPECT_EQ(track.get_attr("gltf-channel").asInt(),channel);
            EXPECT_STREQ(track.get_attr("type").cstring(),"vector");
            EXPECT_STREQ(track.get_attr("interpolation").cstring(),"linear");
            auto times=track.get_attr("times").asArray(),values=track.get_attr("values").asArray();
            ASSERT_EQ(times.length(),2);EXPECT_DOUBLE_EQ(times.get(0).asFloat(),0);EXPECT_DOUBLE_EQ(times.get(1).asFloat(),1);
            ASSERT_EQ(values.length(),6);
            for(unsigned v=0;v<6;v++) EXPECT_DOUBLE_EQ(values.get(v).asFloat(),channel%2?(v<3?1:2):(v<3?0:v-2));
        }
    }
}

TEST_F(ModelInputTest, SceneAssetAnimationRejectsAuthoredAndExpandedQuotaOverflow) {
    const struct {unsigned channels,skins;const char* reason;} cases[]={
        {1025,0,"animation channel quota exceeded"},{256,4,"expanded animation track quota exceeded"}};
    for(const auto& c:cases) {
        SCOPED_TRACE(c.reason);StrBuf* source=gltf_channel_quota_model(c.channels,c.skins);
        Input* input=parse(source->str,"scene3d-asset","channel-quota.gltf");strbuf_free(source);
        ASSERT_NE(input,nullptr);ASSERT_TRUE(input->parse_failed);
        EXPECT_NE(strstr(input->parse_error_message,c.reason),nullptr)<<input->parse_error_message;
    }
}

TEST_F(ModelInputTest, SceneAssetBuildsA3dSkeletonAndPersistentActionTracks) {
    Input* input=load_scene_asset("test/demo/scene3d/assets/loading/puppet.a3d");ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    ElementReader root(input->root),rig=root.findChildElement("skeleton"),clip=root.findChildElement("animation-clip");
    EXPECT_EQ(rig.findChildElement("bone").findChildElement("bone").childCount(),0);
    ASSERT_EQ(clip.childCount(),4);EXPECT_EQ(clip.get_attr("duration").asFloat(),2);
    EXPECT_EQ(clip.childAt(0).asElement().get_attr("times").asArray().length(),5);
    auto child_positions=clip.childAt(2).asElement().get_attr("values").asArray();
    EXPECT_EQ(child_positions.get(3).asFloat(),0);
    EXPECT_NEAR(child_positions.get(6).asFloat(),.6,1e-6);
    EXPECT_NEAR(child_positions.get(9).asFloat(),.6,1e-6);
    auto geometry=root.findChildElement("mesh").findChildElement("geometry");
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(),36);
    EXPECT_EQ(geometry.get_attr("skin-indices").asArray().length(),48);
}

TEST_F(ModelInputTest, SceneAssetRejectsUnsupportedRequiredExtensionsAndBrokenTopology) {
    const char* invalid[]={
        "{\"asset\":{\"version\":\"2.0\"},\"extensionsRequired\":[\"KHR_draco_mesh_compression\"]}",
        "{\"asset\":{\"version\":\"2.0\"},\"nodes\":[{\"children\":[1]},{\"children\":[0]}]}",
        "{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\"data:application/octet-stream;base64,AAAA\",\"byteLength\":8}]}",
        "{\"asset\":{\"version\":\"2.0\"},\"nodes\":[{\"mesh\":0}],\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0}}]}],\"accessors\":[{\"count\":3,\"type\":\"VEC3\",\"componentType\":5126,\"bufferView\":0}],\"bufferViews\":[{\"buffer\":0,\"byteLength\":4}],\"buffers\":[{\"uri\":\"data:application/octet-stream;base64,AAAAAA==\",\"byteLength\":4}]}"
    };
    for(const char* source:invalid) {Input* input=parse(source,"scene3d-asset","fixture.gltf");ASSERT_NE(input,nullptr);EXPECT_TRUE(input->parse_failed);EXPECT_EQ(get_type_id(input->root),LMD_TYPE_ERROR);}
    Input* obj=parse("v 0 0 0\nv 1 0 0\nv 0 1 0\nf -4 2 3\n","scene3d-asset","fixture.obj");ASSERT_NE(obj,nullptr);EXPECT_TRUE(obj->parse_failed);
    Input* command=parse("csh do-not-execute\n","scene3d-asset","fixture.obj");ASSERT_NE(command,nullptr);EXPECT_TRUE(command->parse_failed);
}

TEST_F(ModelInputTest, SceneAssetMaterialDeclarationsAndClampOptionsResolveIndependentlyOfOrder) {
    Input* obj=parse("v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nusemtl painted\nf 1/1 2/1 3/1\no next\nmtllib materials/palette.mtl\n",
        "scene3d-asset","test/demo/scene3d/assets/loading/virtual.obj");
    ASSERT_NE(obj,nullptr);ASSERT_FALSE(obj->parse_failed)<<obj->parse_error_message;
    auto texture=ElementReader(obj->root).findChildElement("resources").findChildElement("texture");
    EXPECT_EQ(texture.get_attr("wrap-s").asFloat(),10497);
    Input* mtl=parse("newmtl checker\nmap_Kd -clamp on textures/checker.png\n",
        "scene3d-asset","test/demo/scene3d/assets/loading/virtual.mtl");
    ASSERT_NE(mtl,nullptr);ASSERT_FALSE(mtl->parse_failed)<<mtl->parse_error_message;
    auto clamped=ElementReader(mtl->root).findChildElement("resources").findChildElement("texture");
    EXPECT_EQ(clamped.get_attr("wrap-s").asFloat(),33071);EXPECT_EQ(clamped.get_attr("wrap-t").asFloat(),33071);
    Input* missing=parse("mtllib definitely_missing_loader_fixture.mtl\n","scene3d-asset","fixture.obj");
    ASSERT_NE(missing,nullptr);EXPECT_TRUE(missing->parse_failed);
}

// A minimal binary FBX writer for property-kind and malformed-record cases
// (Lambda_Pkg_Motion.md §4.2, §4.3, §11).
struct FbxTestWriter {
    StrBuf* out = strbuf_new();
    bool wide;
    struct Record { size_t start, props; uint64_t count; size_t name; };
    explicit FbxTestWriter(uint32_t version = 7400) : wide(version >= 7500) {
        strbuf_append_str_n(out, "Kaydara FBX Binary  \0\x1a\0", 23); le(version, 4);
    }
    ~FbxTestWriter() { strbuf_free(out); }
    size_t header() const { return wide ? 25 : 13; }
    void le(uint64_t value, int bytes) { for (int i = 0; i < bytes; i++) strbuf_append_char(out, (char)(value >> (8 * i))); }
    void patch(size_t at, uint64_t value, int bytes) { for (int i = 0; i < bytes; i++) out->str[at + i] = (char)(value >> (8 * i)); }
    void zeros(size_t n) { for (size_t i = 0; i < n; i++) strbuf_append_char(out, 0); }
    Record open(const char* name) {
        Record r = {out->length, 0, 0, strlen(name)};
        zeros(header()); strbuf_append_str(out, name); r.props = out->length;
        return r;
    }
    void scalar(Record& r, char code, uint64_t bits, int bytes) { strbuf_append_char(out, code); le(bits, bytes); r.count++; }
    void bytes(Record& r, char code, const char* data, size_t n) {
        strbuf_append_char(out, code); le(n, 4); strbuf_append_str_n(out, data, n); r.count++;
    }
    void array(Record& r, char code, uint32_t count, const void* data, size_t n, uint32_t encoding = 0) {
        strbuf_append_char(out, code); le(count, 4); le(encoding, 4); le(n, 4);
        strbuf_append_str_n(out, (const char*)data, n); r.count++;
    }
    // ends the property list; children follow, then close()
    size_t props_done(Record& r) { return out->length - r.props; }
    void close(Record& r, size_t props_length, bool sentinel) {
        if (sentinel) zeros(header());
        int w = wide ? 8 : 4;
        patch(r.start, out->length, w); patch(r.start + w, r.count, w); patch(r.start + 2 * w, props_length, w);
        out->str[r.start + 3 * w] = (char)r.name;
    }
    void leaf(const char* name, int32_t value) {
        Record r = open(name); scalar(r, 'I', (uint32_t)value, 4); close(r, props_done(r), false);
    }
    void end() { zeros(header()); }
};

TEST_F(ModelInputTest, FbxBinaryPreservesPropertyKindsAndRewritesObjectNames) {
    FbxTestWriter fbx;
    FbxTestWriter::Record r = fbx.open("Kinds");
    double real = 0.25; float single = 0.5f; uint32_t single_bits; memcpy(&single_bits, &single, 4);
    uint64_t real_bits; memcpy(&real_bits, &real, 8);
    fbx.scalar(r, 'C', 1, 1); fbx.scalar(r, 'Y', (uint16_t)-7, 2); fbx.scalar(r, 'I', (uint32_t)-70000, 4);
    fbx.scalar(r, 'F', single_bits, 4); fbx.scalar(r, 'D', real_bits, 8); fbx.scalar(r, 'L', 46186158000ull, 8);
    fbx.bytes(r, 'S', "mixamorig:Hips\0\1Model", 21); fbx.bytes(r, 'S', "", 0);
    fbx.bytes(r, 'R', "\x89PNG", 4); fbx.bytes(r, 'R', "", 0);
    int32_t ints[3] = {0, 1, -3}; int64_t longs[2] = {0, 1539538600}; uint8_t flags[3] = {0, 2, 1};
    double values[4] = {1.0, 2.0, 3.0, 4.0};
    fbx.array(r, 'i', 3, ints, sizeof(ints)); fbx.array(r, 'l', 2, longs, sizeof(longs));
    fbx.array(r, 'b', 3, flags, sizeof(flags));
    uLongf packed_length = compressBound(sizeof(values)); Bytef packed[256];
    ASSERT_EQ(compress(packed, &packed_length, (const Bytef*)values, sizeof(values)), Z_OK);
    fbx.array(r, 'd', 4, packed, packed_length, 1);
    size_t length = fbx.props_done(r);
    fbx.leaf("Child", 5);
    fbx.close(r, length, true); fbx.end();
    Input* input = parse(fbx.out->str, nullptr, "kinds.fbx", fbx.out->length);
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    ElementReader root(input->root);
    EXPECT_TRUE(root.hasTag("fbx")); EXPECT_TRUE(root.get_attr("binary").asBool());
    EXPECT_EQ(root.get_attr("version").asInt(), 7400);
    ElementReader kinds = root.findChildElement("Kinds");
    ArrayReader props = kinds.get_attr("props").asArray();
    ASSERT_EQ(props.length(), 14);
    EXPECT_TRUE(props.get(0).asBool());
    Item i16 = props.get(1).item(), i32 = props.get(2).item(), f32 = props.get(3).item();
    EXPECT_EQ(NUM_SIZED_SUBTYPE(i16.item), NUM_INT16); EXPECT_EQ(props.get(1).asInt(), -7);
    EXPECT_EQ(NUM_SIZED_SUBTYPE(i32.item), NUM_INT32); EXPECT_EQ(props.get(2).asInt(), -70000);
    EXPECT_EQ(NUM_SIZED_SUBTYPE(f32.item), NUM_FLOAT32); EXPECT_DOUBLE_EQ(props.get(3).asFloat(), 0.5);
    EXPECT_DOUBLE_EQ(props.get(4).asFloat(), 0.25);
    EXPECT_EQ(props.get(5).getType(), LMD_TYPE_INT64); EXPECT_EQ(props.get(5).asInt(), 46186158000ll);
    EXPECT_STREQ(props.get(6).asString()->chars, "Model::mixamorig:Hips");
    EXPECT_TRUE(props.get(7).isNull());
    EXPECT_EQ(props.get(8).getType(), LMD_TYPE_BINARY); EXPECT_TRUE(props.get(9).isNull());
    const ArrayNumElemType kinds_expected[] = {ELEM_INT32, ELEM_INT64, ELEM_BOOL, ELEM_FLOAT64};
    for (int i = 0; i < 4; i++) {
        Item array = props.get(10 + i).item();
        ASSERT_EQ(get_type_id(array), LMD_TYPE_ARRAY_NUM);
        EXPECT_EQ(array.array_num->get_elem_type(), kinds_expected[i]);
    }
    EXPECT_EQ(props.get(10).asArray().get(2).asInt(), -3);
    EXPECT_TRUE(props.get(12).asArray().get(1).asBool());
    EXPECT_DOUBLE_EQ(props.get(13).asArray().get(3).asFloat(), 4.0);
    EXPECT_EQ(kinds.findChildElement("Child").get_attr("props").asArray().get(0).asInt(), 5);
}

TEST_F(ModelInputTest, FbxBinaryRejectsMalformedRecordsArraysAndVersions) {
    auto rejects = [&](FbxTestWriter& fbx, const char* reason, size_t length = SIZE_MAX) {
        Input* input = parse(fbx.out->str, "fbx", nullptr, length == SIZE_MAX ? fbx.out->length : length);
        ASSERT_NE(input, nullptr); EXPECT_TRUE(input->parse_failed) << reason;
        ASSERT_NE(input->parse_error_message, nullptr) << reason;
        EXPECT_NE(strstr(input->parse_error_message, reason), nullptr) << input->parse_error_message;
    };
    double values[4] = {1, 2, 3, 4};
    uLongf packed_length = compressBound(sizeof(values)); Bytef packed[256];
    ASSERT_EQ(compress(packed, &packed_length, (const Bytef*)values, sizeof(values)), Z_OK);
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.array(r, 'd', 3, packed, packed_length, 1);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "compressed array does not inflate to exactly its element count"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.array(r, 'd', 5, packed, packed_length, 1);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "compressed array does not inflate to exactly its element count"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.array(r, 'd', 3, values, sizeof(values));
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "raw array size does not match"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.array(r, 'd', 8388609, packed, packed_length, 1);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "array of 8388609 elements exceeds 8388608"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.array(r, 'd', 4, packed, packed_length, 2);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "unknown array encoding"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.scalar(r, 'Z', 0, 4);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "unknown property type code"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.scalar(r, 'I', 1, 4);
      fbx.close(r, fbx.props_done(r) + 1, false); fbx.end();
      rejects(fbx, "property list overruns the record"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.scalar(r, 'I', 1, 4); fbx.scalar(r, 'I', 2, 4);
      size_t length = fbx.props_done(r); r.count = 1; fbx.close(r, length, false); fbx.end();
      rejects(fbx, "property list length does not match"); }
    { FbxTestWriter fbx; FbxTestWriter::Record r = fbx.open("A"); fbx.bytes(r, 'S', "abc", 3);
      fbx.patch(r.props + 1, 400, 4); fbx.close(r, fbx.props_done(r), false); fbx.end();
      rejects(fbx, "string data overruns its record"); }
    { // a child whose end offset lies past its parent
      FbxTestWriter fbx; FbxTestWriter::Record parent = fbx.open("Parent"); size_t length = fbx.props_done(parent);
      FbxTestWriter::Record child = fbx.open("Child"); fbx.scalar(child, 'I', 1, 4); fbx.close(child, fbx.props_done(child), false);
      fbx.close(parent, length, true); fbx.patch(child.start, fbx.out->length + 10, 4); fbx.end();
      rejects(fbx, "record end offset outside its parent"); }
    { // nested records that stop short of their parent's end
      FbxTestWriter fbx; FbxTestWriter::Record parent = fbx.open("Parent"); size_t length = fbx.props_done(parent);
      fbx.leaf("Child", 1); fbx.close(parent, length, true); fbx.zeros(4);
      fbx.patch(parent.start, fbx.out->length, 4); fbx.end();
      rejects(fbx, "nested records do not end at the record end"); }
    { // 65 levels of nesting
      FbxTestWriter fbx; FbxTestWriter::Record levels[65]; size_t lengths[65];
      for (int i = 0; i < 65; i++) { levels[i] = fbx.open("N"); lengths[i] = fbx.props_done(levels[i]); }
      for (int i = 64; i >= 0; i--) fbx.close(levels[i], lengths[i], true);
      fbx.end();
      rejects(fbx, "records nest deeper than 64"); }
    { FbxTestWriter fbx; fbx.leaf("A", 1); fbx.end();
      for (size_t cut : {(size_t)20, (size_t)30, fbx.out->length - 14, fbx.out->length - 1}) {
          SCOPED_TRACE(cut);
          Input* input = parse(fbx.out->str, "fbx", nullptr, cut);
          ASSERT_NE(input, nullptr); EXPECT_TRUE(input->parse_failed);
      } }
    { FbxTestWriter fbx(6100); fbx.end(); rejects(fbx, "FBX 6.x and older use another object model"); }
    { FbxTestWriter fbx(7800); fbx.end(); rejects(fbx, "newer than FBX 7.7"); }
    { FbxTestWriter fbx(7500); FbxTestWriter::Record r = fbx.open("Wide"); fbx.scalar(r, 'I', 9, 4);
      fbx.close(r, fbx.props_done(r), false); fbx.end();
      Input* input = parse(fbx.out->str, "fbx", nullptr, fbx.out->length);
      ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
      EXPECT_EQ(ElementReader(input->root).findChildElement("Wide").get_attr("props").asArray().get(0).asInt(), 9); }
}

TEST_F(ModelInputTest, FbxAsciiMapsNumbersArraysAndBareWordsAndRejectsMalformedText) {
    const char* header = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\n";
    char text[512];
    snprintf(text, sizeof(text), "%sObjects:  {\n\tGeometry: 7, \"Geometry::Body\", \"Mesh\" {\n"
        "\t\tVertices: *4 {\n\t\t\ta: 0,1,\n\t\t\t2.5,-3e1\n\t\t} \n\t\tShading: T ; comment\n\t}\n}\n", header);
    Input* input = parse(text, nullptr, "scene.fbx");
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    ElementReader root(input->root);
    EXPECT_FALSE(root.get_attr("binary").asBool()); EXPECT_EQ(root.get_attr("version").asInt(), 7400);
    ElementReader geometry = root.findChildElement("Objects").findChildElement("Geometry");
    EXPECT_EQ(geometry.get_attr("props").asArray().get(0).getType(), LMD_TYPE_INT);
    Item vertices = geometry.findChildElement("Vertices").get_attr("props").asArray().get(0).item();
    ASSERT_EQ(get_type_id(vertices), LMD_TYPE_ARRAY_NUM);
    EXPECT_EQ(vertices.array_num->get_elem_type(), ELEM_FLOAT64);
    EXPECT_DOUBLE_EQ(ItemReader(vertices.to_const()).asArray().get(3).asFloat(), -30.0);
    EXPECT_TRUE(geometry.findChildElement("Shading").get_attr("props").asArray().get(0).isSymbol());
    static const struct { const char* body; const char* reason; } invalid[] = {
        {"A: *3 {\n a: 1,2\n}\n", "array has fewer values than its length"},
        {"A: *1 {\n a: 1,2\n}\n", "array has more values than its length"},
        {"A: 1.#INF\n", "malformed number"},
        {"A: \"open\n", "unterminated string"},
        {"A:  {\n B: 1\n", "unterminated record body"},
        {"A: 1 2\n", "unexpected text after a record"},
        {"}\n", "unmatched '}'"},
    };
    for (const auto& c : invalid) {
        SCOPED_TRACE(c.body);
        snprintf(text, sizeof(text), "%s%s", header, c.body);
        Input* bad = parse(text, "fbx");
        ASSERT_NE(bad, nullptr); EXPECT_TRUE(bad->parse_failed);
        ASSERT_NE(bad->parse_error_message, nullptr);
        EXPECT_NE(strstr(bad->parse_error_message, c.reason), nullptr) << bad->parse_error_message;
    }
    Input* unversioned = parse("; FBX 7.4.0 project file\nObjects:  {\n}\n", "fbx");
    ASSERT_NE(unversioned, nullptr); EXPECT_TRUE(unversioned->parse_failed);
    EXPECT_NE(strstr(unversioned->parse_error_message, "missing FBXHeaderExtension FBXVersion"), nullptr);
}

TEST_F(ModelInputTest, FbxDetectionUsesTheBinarySignatureAndTheAsciiHeader) {
    MimeDetector* detector = mime_detector_init();
    EXPECT_STREQ(detect_mime_from_filename(detector, "Character.FBX"), "model/x-fbx");
    EXPECT_STREQ(detect_mime_from_content(detector, "Kaydara FBX Binary  \0\x1a\0\xe8\x1c\0\0", 27), "model/x-fbx");
    EXPECT_STREQ(detect_mime_from_content(detector, "; FBX 7.4.0 project file\n", 25), "model/x-fbx");
    EXPECT_STRNE(detect_mime_from_content(detector, "Kaydara FBX Binary  X", 21), "model/x-fbx");
    EXPECT_STREQ(mime_extension_from_content_type("model/x-fbx"), ".fbx");
    mime_detector_destroy(detector);
    FbxTestWriter fbx; fbx.leaf("A", 1); fbx.end();
    Input* input = parse(fbx.out->str, nullptr, nullptr, fbx.out->length);
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    EXPECT_TRUE(ElementReader(input->root).hasTag("fbx"));
}

// ---- EXT_meshopt_compression, KHR texture/emission/light extensions, STL, PLY, glTF export ----

// a mode-3 (raw delta) attribute stream with a zero baseline: valid for any input
static void meshopt_test_attributes(StrBuf* out, const uint8_t* data, size_t count, size_t stride) {
    strbuf_append_char(out, (char)0xa0);
    size_t block = (8192 / stride) & ~(size_t)15; if (block > 256) block = 256;
    uint8_t last[256] = {};
    for (size_t offset = 0; offset < count; offset += block) {
        size_t n = count - offset < block ? count - offset : block, groups = (n + 15) / 16;
        for (size_t k = 0; k < stride; k++) {
            for (size_t h = 0; h < (groups + 3) / 4; h++) strbuf_append_char(out, (char)0xff);
            for (size_t i = 0; i < groups * 16; i++) {
                uint8_t delta = i < n ? (uint8_t)(data[(offset + i) * stride + k] - (i ? data[(offset + i - 1) * stride + k] : last[k])) : 0;
                strbuf_append_char(out, (char)(uint8_t)((delta << 1) ^ (uint8_t)((int8_t)delta >> 7)));
            }
            last[k] = data[(offset + n - 1) * stride + k];
        }
    }
    size_t tail = stride < 32 ? 32 : stride;
    for (size_t i = 0; i < tail; i++) strbuf_append_char(out, 0);
}

TEST_F(ModelInputTest, MeshoptAttributeGroupsDecodeEveryModeAndEscape) {
    // lane 0 raw, lane 1 4-bit with an escaped 40, lane 2 2-bit with an escaped 60, lane 3 raw.
    StrBuf* s = strbuf_new(); strbuf_append_char(s, (char)0xa0);
    const uint8_t lane0[] = {3, 20, 2}, lane1[] = {2, 0xf3, 0, 0, 0, 0, 0, 0, 0, 40}, lane2[] = {1, 0xc0, 0, 0, 0, 60}, lane3[] = {3, 80, 81};
    strbuf_append_str_n(s, (const char*)lane0, 3); for (int i = 0; i < 14; i++) strbuf_append_char(s, 0);
    strbuf_append_str_n(s, (const char*)lane1, sizeof(lane1)); strbuf_append_str_n(s, (const char*)lane2, sizeof(lane2));
    strbuf_append_str_n(s, (const char*)lane3, 3); for (int i = 0; i < 14; i++) strbuf_append_char(s, 0);
    for (int i = 0; i < 32; i++) strbuf_append_char(s, 0);
    uint8_t out[8] = {};
    EXPECT_EQ(lambda::meshopt_decode(out, 2, 4, (const uint8_t*)s->str, s->length, "ATTRIBUTES", nullptr), nullptr);
    const uint8_t expected[] = {10, 20, 30, 40, 11, 18, 30, 255};
    EXPECT_EQ(memcmp(out, expected, 8), 0);
    // a missing tail byte or an unknown codec version is rejected.
    EXPECT_NE(lambda::meshopt_decode(out, 2, 4, (const uint8_t*)s->str, s->length - 1, "ATTRIBUTES", nullptr), nullptr);
    s->str[0] = (char)0xa1; EXPECT_NE(lambda::meshopt_decode(out, 2, 4, (const uint8_t*)s->str, s->length, "ATTRIBUTES", nullptr), nullptr);
    strbuf_free(s);
}

TEST_F(ModelInputTest, MeshoptAttributesCarryTheBaselineAcrossBlocks) {
    // 600 elements of stride 12 span three 256-element blocks.
    const size_t count = 600, stride = 12; uint8_t source[count * stride], out[count * stride];
    for (size_t i = 0; i < sizeof(source); i++) source[i] = (uint8_t)(i * 37 + (i / stride) * 11);
    StrBuf* s = strbuf_new(); meshopt_test_attributes(s, source, count, stride);
    EXPECT_EQ(lambda::meshopt_decode(out, count, stride, (const uint8_t*)s->str, s->length, "ATTRIBUTES", "NONE"), nullptr);
    EXPECT_EQ(memcmp(out, source, sizeof(source)), 0);
    strbuf_free(s);
}

TEST_F(ModelInputTest, MeshoptTrianglesFollowEdgeAndVertexFifos) {
    // codes: fe(00) reset, edge+next, edge+last+1, edge+free index, codeaux table, ff with three free indices.
    const uint8_t stream[] = {0xe1, 0xfe, 0x10, 0x0e, 0x0f, 0xf0, 0xff, 0x00, 0x08, 0xff, 0x04, 0x02, 0x02,
        0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t out[18] = {};
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)out, 18, 4, stream, sizeof(stream), "TRIANGLES", nullptr), nullptr);
    const uint32_t expected[] = {0, 1, 2, 2, 1, 3, 2, 3, 1, 2, 1, 5, 4, 5, 1, 7, 8, 9};
    for (unsigned i = 0; i < 18; i++) EXPECT_EQ(out[i], expected[i]) << i;
    uint16_t narrow[18] = {};
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)narrow, 18, 2, stream, sizeof(stream), "TRIANGLES", nullptr), nullptr);
    EXPECT_EQ(narrow[17], 9);
    // trailing data, a non-multiple-of-three count and a filter are all invalid.
    uint8_t padded[sizeof(stream) + 1]; memcpy(padded, stream, 13); padded[13] = 0; memcpy(padded + 14, stream + 13, 16);
    EXPECT_NE(lambda::meshopt_decode((uint8_t*)out, 18, 4, padded, sizeof(padded), "TRIANGLES", nullptr), nullptr);
    EXPECT_NE(lambda::meshopt_decode((uint8_t*)out, 17, 4, stream, sizeof(stream), "TRIANGLES", nullptr), nullptr);
    EXPECT_NE(lambda::meshopt_decode((uint8_t*)out, 18, 4, stream, sizeof(stream), "TRIANGLES", "OCTAHEDRAL"), nullptr);
}

TEST_F(ModelInputTest, MeshoptIndexSequencesUseTwoBaselines) {
    const uint8_t stream[] = {0xd1, 20, 4, 0x91, 0x03, 4, 0, 0, 0, 0};
    uint32_t out[4] = {};
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)out, 4, 4, stream, sizeof(stream), "INDICES", nullptr), nullptr);
    EXPECT_EQ(out[0], 5u); EXPECT_EQ(out[1], 6u); EXPECT_EQ(out[2], 100u); EXPECT_EQ(out[3], 7u);
    EXPECT_NE(lambda::meshopt_decode((uint8_t*)out, 5, 4, stream, sizeof(stream), "INDICES", nullptr), nullptr);
}

TEST_F(ModelInputTest, MeshoptFiltersReconstructNormalsQuaternionsAndFloats) {
    // octahedral: +Z, +X, and a folded lower-hemisphere direction.
    StrBuf* s = strbuf_new();
    const int8_t oct[] = {0, 0, 127, 5, 127, 0, 127, -7, -100, 50, 127, 0};
    meshopt_test_attributes(s, (const uint8_t*)oct, 3, 4);
    int8_t normals[12];
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)normals, 3, 4, (const uint8_t*)s->str, s->length, "ATTRIBUTES", "OCTAHEDRAL"), nullptr);
    const int8_t expected_oct[] = {0, 0, 127, 5, 127, 0, 0, -7, -115, 40, -34, 0};
    for (unsigned i = 0; i < 12; i++) EXPECT_EQ(normals[i], expected_oct[i]) << i;
    // quaternion: largest w with x = 1/sqrt2, and largest x stored in slot 0.
    strbuf_reset(s);
    const int16_t quat[] = {8191, 0, 0, 0x1fff, 8191, 0, 0, 0x1ffc};
    meshopt_test_attributes(s, (const uint8_t*)quat, 2, 8);
    int16_t q[8];
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)q, 2, 8, (const uint8_t*)s->str, s->length, "ATTRIBUTES", "QUATERNION"), nullptr);
    EXPECT_EQ(q[0], 23170); EXPECT_EQ(q[1], 0); EXPECT_EQ(q[2], 0); EXPECT_EQ(q[3], 23170);
    EXPECT_EQ(q[4], 23170); EXPECT_EQ(q[5], 23170); EXPECT_EQ(q[6], 0); EXPECT_EQ(q[7], 0);
    // exponential: 6 * 2^-2 and -3 * 2^1.
    strbuf_reset(s);
    const uint32_t exp[] = {0xfe000006u, 0x01fffffdu};
    meshopt_test_attributes(s, (const uint8_t*)exp, 1, 8);
    float f[2];
    ASSERT_EQ(lambda::meshopt_decode((uint8_t*)f, 1, 8, (const uint8_t*)s->str, s->length, "ATTRIBUTES", "EXPONENTIAL"), nullptr);
    EXPECT_FLOAT_EQ(f[0], 1.5f); EXPECT_FLOAT_EQ(f[1], -6.f);
    EXPECT_NE(lambda::meshopt_decode((uint8_t*)f, 1, 8, (const uint8_t*)s->str, s->length, "ATTRIBUTES", "OCTAGONAL"), nullptr);
    strbuf_free(s);
}

static StrBuf* meshopt_test_model(bool required) {
    // compressed positions and triangle indices in buffer 0; buffer 1 is the fallback.
    const float positions[] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    StrBuf* data = strbuf_new(); meshopt_test_attributes(data, (const uint8_t*)positions, 3, 12);
    size_t attributes = data->length;
    const uint8_t triangles[] = {0xe1, 0xfe, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    strbuf_append_str_n(data, (const char*)triangles, sizeof(triangles));
    char* encoded = base64_encode_alloc((const uint8_t*)data->str, data->length, BASE64_STD);
    StrBuf* json = strbuf_new();
    strbuf_append_format(json, R"({"asset":{"version":"2.0"},"extensionsUsed":["EXT_meshopt_compression"],%s
        "buffers":[{"byteLength":%zu,"uri":"data:application/octet-stream;base64,%s"},
            {"byteLength":44,"extensions":{"EXT_meshopt_compression":{"fallback":true}}}],
        "bufferViews":[{"buffer":1,"byteLength":36,"byteStride":12,"extensions":{"EXT_meshopt_compression":
            {"buffer":0,"byteLength":%zu,"byteStride":12,"count":3,"mode":"ATTRIBUTES"}}},
            {"buffer":1,"byteOffset":36,"byteLength":6,"extensions":{"EXT_meshopt_compression":
            {"buffer":0,"byteOffset":%zu,"byteLength":%zu,"byteStride":2,"count":3,"mode":"TRIANGLES"}}}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
            {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],"nodes":[{"mesh":0}]})",
        required ? R"("extensionsRequired":["EXT_meshopt_compression"],)" : "",
        data->length, encoded, attributes, attributes, sizeof(triangles));
    mem_free(encoded); strbuf_free(data); return json;
}

TEST_F(ModelInputTest, SceneAssetDecodesMeshoptViewsInsteadOfFallbackBuffers) {
    for (bool required : {true, false}) {
        SCOPED_TRACE(required);
        StrBuf* json = meshopt_test_model(required);
        Input* input = parse(json->str, "scene3d-asset", "meshopt.gltf"); strbuf_free(json);
        ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
        auto mesh = ElementReader(input->root).findChildElement("group").findChildElement("group").findChildElement("mesh");
        auto positions = mesh.findChildElement("geometry").get_attr("positions").asArray();
        ASSERT_EQ(positions.length(), 9);
        EXPECT_DOUBLE_EQ(positions.get(3).asFloat(), 1); EXPECT_DOUBLE_EQ(positions.get(7).asFloat(), 1);
    }
    // an unknown meshopt mode is refused.
    StrBuf* json = meshopt_test_model(true);
    char* compressed = strstr(json->str, "\"mode\":\"ATTRIBUTES\"");
    ASSERT_NE(compressed, nullptr); memcpy(compressed, "\"mode\":\"ATTRIBUTEX\"", 19);
    Input* bad = parse(json->str, "scene3d-asset", "meshopt-bad.gltf"); strbuf_free(json);
    ASSERT_NE(bad, nullptr); EXPECT_TRUE(bad->parse_failed);
}

static const char* textured_extension_model = R"({"asset":{"version":"2.0"},
    "extensionsUsed":["KHR_texture_transform","KHR_materials_emissive_strength","KHR_lights_punctual"],
    "extensions":{"KHR_lights_punctual":{"lights":[{"type":"directional","intensity":2},
        {"type":"point","color":[1,0,0],"range":5,"name":"lamp"},
        {"type":"spot","spot":{"innerConeAngle":0.2,"outerConeAngle":0.4}}]}},
    "buffers":[{"byteLength":60,"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"}],
    "bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24}],
    "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},{"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"}],
    "images":[{"uri":"data:image/png;base64,AAAA"}],"textures":[{"source":0}],
    "materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0,"extensions":{"KHR_texture_transform":{"offset":[0.5,0],"scale":[2,2]}}}},
        "emissiveFactor":[1,0,0],"extensions":{"KHR_materials_emissive_strength":{"emissiveStrength":3}}}],
    "meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"material":0}]}],
    "nodes":[{"mesh":0},{"extensions":{"KHR_lights_punctual":{"light":0}}},
        {"extensions":{"KHR_lights_punctual":{"light":1}},"translation":[0,2,0]},{"extensions":{"KHR_lights_punctual":{"light":2}}}]})";

TEST_F(ModelInputTest, SceneAssetPreservesTextureTransformsAndMapsEmissionAndPunctualLights) {
    Input* input = parse(textured_extension_model, "scene3d-asset", "extensions.gltf");
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    ElementReader root(input->root);
    ElementReader material=root.findChildElement("resources").findChildElement("material");
    lam::ArrayList<ElementReader> geometry_records,light_records;model_elements(root,"geometry",&geometry_records);model_elements(root,"light",&light_records);
    ASSERT_EQ(geometry_records.size(),1u);ASSERT_EQ(light_records.size(),3u);
    ElementReader geometry=geometry_records[0];auto* lights=light_records.data();unsigned light_count=(unsigned)light_records.size();
    // geometry stays untransformed; the map owns its lower-origin affine matrix.
    auto uv = geometry.get_attr("uvs").asArray(); ASSERT_EQ(uv.length(), 6);
    EXPECT_DOUBLE_EQ(uv.get(0).asFloat(), 0); EXPECT_DOUBLE_EQ(uv.get(1).asFloat(), 1);
    EXPECT_DOUBLE_EQ(uv.get(2).asFloat(), 1); EXPECT_DOUBLE_EQ(uv.get(5).asFloat(), 0);
    auto matrix=root.findChildElement("resources").findChildElement("texture").get_attr("uv-transform").asArray();
    ASSERT_EQ(matrix.length(),6);EXPECT_DOUBLE_EQ(matrix.get(0).asFloat(),2);EXPECT_DOUBLE_EQ(matrix.get(2).asFloat(),.5);
    EXPECT_DOUBLE_EQ(matrix.get(4).asFloat(),2);EXPECT_DOUBLE_EQ(matrix.get(5).asFloat(),-1);
    ElementReader texture=root.findChildElement("resources").findChildElement("texture");
    EXPECT_DOUBLE_EQ(texture.get_attr("gltf-uv-offset").asArray().get(0).asFloat(),.5);
    EXPECT_DOUBLE_EQ(texture.get_attr("gltf-uv-scale").asArray().get(1).asFloat(),2);
    EXPECT_DOUBLE_EQ(texture.get_attr("gltf-uv-rotation").asFloat(),0);
    EXPECT_STREQ(material.get_attr("emissive").cstring(), "#ff0000");
    EXPECT_DOUBLE_EQ(material.get_attr("emissive-intensity").asFloat(), 3);
    ASSERT_EQ(light_count, 3u);
    EXPECT_STREQ(lights[0].get_attr("type").cstring(), "directional");
    // physical glTF intensities arrive divided by π: native units carry the physical response's π (SP1)
    EXPECT_DOUBLE_EQ(lights[0].get_attr("intensity").asFloat(), 2 / M_PI);
    EXPECT_EQ(lights[0].get_attr("target").asArray().get(2).asFloat(), -1);
    EXPECT_STREQ(lights[1].get_attr("color").cstring(), "#ff0000");
    EXPECT_DOUBLE_EQ(lights[1].get_attr("distance").asFloat(), 5);
    EXPECT_TRUE(lights[1].get_attr("target").isNull());
    EXPECT_STREQ(lights[1].get_attr("name").cstring(), "lamp");
    EXPECT_DOUBLE_EQ(lights[2].get_attr("angle").asFloat(), .4);
    EXPECT_DOUBLE_EQ(lights[2].get_attr("penumbra").asFloat(), .5);
}

TEST_F(ModelInputTest, SceneAssetMapsTexturedEmissionAndRejectsInvalidExtensionValues) {
    StrBuf* source = strbuf_new(); strbuf_append_str(source, textured_extension_model);
    char* factor = strstr(source->str, "\"emissiveFactor\""); ASSERT_NE(factor, nullptr);
    StrBuf* textured = strbuf_new(); strbuf_append_str_n(textured, source->str, factor - source->str);
    strbuf_append_str(textured, "\"emissiveTexture\":{\"index\":0},"); strbuf_append_str(textured, factor);
    Input* input = parse(textured->str, "scene3d-asset", "textured-emission.gltf");
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    // a standard material's emission is its factor times its emissive map
    ElementReader material = ElementReader(input->root).findChildElement("resources").findChildElement("material");
    EXPECT_STREQ(material.get_attr("type").cstring(), "standard");
    EXPECT_STREQ(material.get_attr("emissive").cstring(), "#ff0000");
    EXPECT_FALSE(material.get_attr("emissive-texture").isNull());
    const char* replacements[][2] = {{"\"outerConeAngle\":0.4", "\"outerConeAngle\":0.1"}, {"\"range\":5", "\"range\":0"},
        {"\"scale\":[2,2]", "\"scale\":[2]"}, {"\"type\":\"point\"", "\"type\":\"area\""}, {"\"light\":2", "\"light\":9"}};
    for (auto& r : replacements) {
        SCOPED_TRACE(r[1]); StrBuf* bad = strbuf_new(); char* at = strstr(source->str, r[0]); ASSERT_NE(at, nullptr);
        strbuf_append_str_n(bad, source->str, at - source->str); strbuf_append_str(bad, r[1]); strbuf_append_str(bad, at + strlen(r[0]));
        Input* failed = parse(bad->str, "scene3d-asset", "bad-extension.gltf"); strbuf_free(bad);
        ASSERT_NE(failed, nullptr); EXPECT_TRUE(failed->parse_failed);
    }
    strbuf_free(textured); strbuf_free(source);
}

static StrBuf* binary_stl(unsigned facets, const char* header = "test part") {
    StrBuf* out = strbuf_new(); char head[80] = {}; strncpy(head, header, 79); strbuf_append_str_n(out, head, 80);
    glb_test_word(out, facets);
    for (unsigned f = 0; f < facets; f++) {
        float values[12] = {0, 0, 1, (float)f, 0, 0, (float)f + 1, 0, 0, (float)f, 1, 0};
        for (float v : values) { uint32_t bits; memcpy(&bits, &v, 4); glb_test_word(out, bits); }
        strbuf_append_char(out, (char)(f == 1 ? 7 : 0)); strbuf_append_char(out, 0);
    }
    return out;
}

TEST_F(ModelInputTest, StlAsciiAndBinaryMapToTypedFacetArrays) {
    ElementReader ascii = parsed("solid wedge\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 1 0 0\n   vertex 0 1 0\n"
        "  endloop\n endfacet\nendsolid wedge\nsolid second\nendsolid\n", "stl");
    EXPECT_STREQ(ascii.get_attr("format").cstring(), "ascii"); EXPECT_STREQ(ascii.get_attr("name").cstring(), "wedge");
    EXPECT_EQ(ascii.get_attr("solids").asInt(), 2);
    EXPECT_EQ(ascii.get_attr("positions").asArray().length(), 3);
    EXPECT_DOUBLE_EQ(ascii.get_attr("normals").asArray().get(0).asArray().get(2).asFloat(), 1);
    StrBuf* stl = binary_stl(3);
    Input* input = parse(stl->str, "stl", nullptr, stl->length);
    ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
    ElementReader binary(input->root);
    EXPECT_STREQ(binary.get_attr("format").cstring(), "binary"); EXPECT_STREQ(binary.get_attr("header").cstring(), "test part");
    EXPECT_EQ(binary.get_attr("positions").asArray().length(), 9);
    EXPECT_EQ(binary.get_attr("attributes").asArray().get(1).asInt(), 7);
    // a header that starts like ASCII must not hide a size-consistent binary body.
    strbuf_free(stl); stl = binary_stl(2, "solid binary");
    EXPECT_FALSE(parse(stl->str, "stl", nullptr, stl->length)->parse_failed);
    EXPECT_TRUE(parse(stl->str, "stl", nullptr, stl->length - 1)->parse_failed);
    strbuf_free(stl);
    const char* invalid[] = {"solid x\n facet normal 0 0 1\n outer loop\n vertex 0 0\n", "solid x\n facet normal 0 0 nan\n",
        "solid x\n facet normal 0 0 1\n outer loop\n vertex 0 0 0\n vertex 1 0 0\n vertex 0 1 0\n vertex 1 1 0\n endloop\n endfacet\nendsolid\n",
        "polygon\n"};
    for (const char* source : invalid) { SCOPED_TRACE(source); EXPECT_TRUE(parse(source, "stl")->parse_failed); }
}

TEST_F(ModelInputTest, PlyAsciiAndBinaryKeepPropertyTypesListsAndComments) {
    ElementReader ascii = parsed("ply\nformat ascii 1.0\ncomment hello\nobj_info scan 3\nelement vertex 2\nproperty float x\n"
        "property uchar red\nelement face 1\nproperty list uchar int vertex_indices\nend_header\n0.5 255\n1 7\n3 0 1 1\n", "ply");
    EXPECT_STREQ(ascii.get_attr("format").cstring(), "ascii");
    EXPECT_STREQ(ascii.get_attr("comments").asArray().get(0).cstring(), "hello");
    EXPECT_STREQ(ascii.get_attr("obj_info").asArray().get(0).cstring(), "scan 3");
    ElementReader vertex = ascii.childAt(0).asElement(), face = ascii.childAt(1).asElement();
    EXPECT_TRUE(vertex.hasTag("vertex")); EXPECT_EQ(vertex.get_attr("count").asInt(), 2);
    EXPECT_DOUBLE_EQ(vertex.get_attr("x").asArray().get(0).asFloat(), .5);
    EXPECT_EQ(vertex.get_attr("red").asArray().get(1).asInt(), 7);
    EXPECT_EQ(face.get_attr("vertex_indices").asArray().get(0).asArray().get(2).asInt(), 1);
    for (bool big : {false, true}) {
        SCOPED_TRACE(big);
        StrBuf* ply = strbuf_new();
        strbuf_append_format(ply, "ply\nformat binary_%s_endian 1.0\nelement vertex 1\nproperty short x\nproperty double y\n"
            "element face 1\nproperty list uchar ushort vertex_indices\nend_header\n", big ? "big" : "little");
        const uint8_t le[] = {0xfe, 0xff, 0, 0, 0, 0, 0, 0, 0xf8, 0x3f, 2, 0x34, 0x12, 1, 0},
            be[] = {0xff, 0xfe, 0x3f, 0xf8, 0, 0, 0, 0, 0, 0, 2, 0x12, 0x34, 0, 1};
        strbuf_append_str_n(ply, (const char*)(big ? be : le), sizeof(le));
        Input* input = parse(ply->str, "ply", nullptr, ply->length);
        ASSERT_NE(input, nullptr); ASSERT_FALSE(input->parse_failed) << input->parse_error_message;
        ElementReader root(input->root);
        EXPECT_EQ(root.childAt(0).asElement().get_attr("x").asArray().get(0).asInt(), -2);
        EXPECT_DOUBLE_EQ(root.childAt(0).asElement().get_attr("y").asArray().get(0).asFloat(), 1.5);
        auto list = root.childAt(1).asElement().get_attr("vertex_indices").asArray().get(0).asArray();
        EXPECT_EQ(list.get(0).asInt(), 0x1234); EXPECT_EQ(list.get(1).asInt(), 1);
        // truncating the last list item is an error.
        EXPECT_TRUE(parse(ply->str, "ply", nullptr, ply->length - 1)->parse_failed);
        strbuf_free(ply);
    }
    const char* invalid[] = {"ply\nformat ascii 2.0\nend_header\n", "ply\nformat ascii 1.0\nelement vertex 1\nproperty float count\nend_header\n1\n",
        "ply\nformat ascii 1.0\nelement vertex 1\nproperty uchar x\nend_header\n256\n", "ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\n",
        "ply\nformat ascii 1.0\nelement vertex 2000000000\nend_header\n", "obj\n"};
    for (const char* source : invalid) { SCOPED_TRACE(source); EXPECT_TRUE(parse(source, "ply")->parse_failed); }
    MimeDetector* detector = mime_detector_init();
    EXPECT_STREQ(detect_mime_from_filename(detector, "scan.ply"), "model/x-ply");
    EXPECT_STREQ(detect_mime_from_filename(detector, "part.stl"), "model/stl");
    mime_detector_destroy(detector);
}

TEST_F(ModelInputTest, SceneAssetConvertsStlFacetsAndPlyPolygonsWithColorsAndNormals) {
    StrBuf* stl = binary_stl(2);
    Input* part = parse(stl->str, "scene3d-asset", "part.stl", stl->length); strbuf_free(stl);
    ASSERT_NE(part, nullptr); ASSERT_FALSE(part->parse_failed) << part->parse_error_message;
    auto geometry = ElementReader(part->root).findChildElement("mesh").findChildElement("geometry");
    // facet normals come from the winding, not the stored (0,0,1).
    EXPECT_EQ(geometry.get_attr("positions").asArray().length(), 18);
    EXPECT_DOUBLE_EQ(geometry.get_attr("normals").asArray().get(2).asFloat(), 1);
    Input* quad = parse("ply\nformat ascii 1.0\ncomment TextureFile data:image/png;base64,AAAA\nelement vertex 4\nproperty float x\nproperty float y\n"
        "property float z\nproperty uchar red\nproperty uchar green\nproperty uchar blue\nproperty float s\nproperty float t\n"
        "element face 2\nproperty list uchar int vertex_indices\nend_header\n"
        "0 0 0 255 0 0 0 0\n1 0 0 0 255 0 1 0\n1 1 0 0 0 255 1 1\n0 1 0 255 255 255 0 1\n4 0 1 2 3\n3 0 0 1\n", "scene3d-asset", "quad.ply");
    ASSERT_NE(quad, nullptr); ASSERT_FALSE(quad->parse_failed) << quad->parse_error_message;
    ElementReader root(quad->root);
    auto mesh = root.findChildElement("mesh"); geometry = mesh.findChildElement("geometry");
    // the quad triangulates to six indices; the zero-area face is dropped.
    EXPECT_EQ(geometry.get_attr("indices").asArray().length(), 6);
    EXPECT_EQ(geometry.get_attr("colors").asArray().length(), 12);
    EXPECT_EQ(geometry.get_attr("uvs").asArray().length(), 8);
    EXPECT_DOUBLE_EQ(geometry.get_attr("normals").asArray().get(2).asFloat(), 1);
    EXPECT_FALSE(root.findChildElement("resources").findChildElement("texture").get_attr("src").isNull());
    const char* invalid[] = {"ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\nend_header\n0 0 0\n",
        "ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\nelement face 1\n"
        "property list uchar int vertex_indices\nend_header\n0 0 0\n3 0 0 4\n",
        "ply\nformat ascii 1.0\nelement vertex 3\nproperty float x\nproperty float y\nproperty float z\nproperty float red\n"
        "element face 1\nproperty list uchar int vertex_indices\nend_header\n0 0 0 1\n1 0 0 1\n0 1 0 1\n3 0 1 2\n"};
    for (const char* source : invalid) { SCOPED_TRACE(source); EXPECT_TRUE(parse(source, "scene3d-asset", "invalid.ply")->parse_failed); }
}

TEST_F(ModelInputTest, GltfExportRoundTripsImportedGeometryMaterialsAndLights) {
    Input* source = parse(textured_extension_model, "scene3d-asset", "extensions.gltf");
    ASSERT_NE(source, nullptr); ASSERT_FALSE(source->parse_failed) << source->parse_error_message;
    for (bool binary : {false, true}) {
        SCOPED_TRACE(binary);
        StrBuf* out = strbuf_new(); const char* error = nullptr;
        ASSERT_TRUE(format_gltf_bytes(source->root, binary, out, &error)) << error;
        if (binary) { ASSERT_GE(out->length, 20u); EXPECT_EQ(memcmp(out->str, "glTF", 4), 0); EXPECT_EQ(out->length % 4, 0u); }
        else EXPECT_NE(strstr(out->str, "\"KHR_lights_punctual\""), nullptr);
        Input* again = parse(out->str, "scene3d-asset", binary ? "export.glb" : "export.gltf", out->length); strbuf_free(out);
        ASSERT_NE(again, nullptr); ASSERT_FALSE(again->parse_failed) << again->parse_error_message;
        // nodes nest one level deeper under the exported root group.
        ElementReader root(again->root), material = root.findChildElement("resources").findChildElement("material");
        EXPECT_STREQ(material.get_attr("emissive").cstring(), "#ff0000");
        EXPECT_DOUBLE_EQ(material.get_attr("emissive-intensity").asFloat(), 3);
        lam::ArrayList<ElementReader> geometry_records,light_records;model_elements(root,"geometry",&geometry_records);model_elements(root,"light",&light_records);
        EXPECT_EQ(light_records.size(),3u);ASSERT_EQ(geometry_records.size(),1u);ElementReader geometry=geometry_records[0];
        auto uv = geometry.get_attr("uvs").asArray(); ASSERT_EQ(uv.length(), 6);
        EXPECT_NEAR(uv.get(2).asFloat(), 1, 1e-6); EXPECT_NEAR(uv.get(5).asFloat(), 0, 1e-6);
        auto matrix=root.findChildElement("resources").findChildElement("texture").get_attr("uv-transform").asArray();
        ASSERT_EQ(matrix.length(),6);EXPECT_NEAR(matrix.get(2).asFloat(),.5,1e-6);EXPECT_NEAR(matrix.get(5).asFloat(),-1,1e-6);
    }
}

TEST_F(ModelInputTest, GlbExportEmbedsDataUriImagesInBinaryViews) {
    Input* source=load_scene_asset("test/scene3d/assets/fidelity/model.gltf");
    ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    StrBuf* out=strbuf_new();const char* error=nullptr;
    ASSERT_TRUE(format_gltf_bytes(source->root,true,out,&error))<<error;
    Input* document=parse(out->str,"glb-document","export.glb",out->length);
    Input* again=parse(out->str,"scene3d-asset","export.glb",out->length);
    strbuf_free(out);ASSERT_NE(document,nullptr);ASSERT_FALSE(document->parse_failed);
    ASSERT_NE(again,nullptr);ASSERT_FALSE(again->parse_failed)<<again->parse_error_message;
    ElementReader root(document->root);MapReader json=root.get_attr("json").asMap();
    auto images=json.get("images").asArray();ASSERT_GT(images.length(),0);
    auto image=images.get(0).asMap();EXPECT_STREQ(image.get("mimeType").cstring(),"image/png");
    EXPECT_TRUE(image.get("uri").isNull());
    int64_t view=image.get("bufferView").asInt();auto views=json.get("bufferViews").asArray();
    ASSERT_GE(view,0);ASSERT_LT(view,views.length());
    auto offset=views.get(view).asMap().get("byteOffset").asInt();
    Item binary=root.childAt(0).asElement().get_attr("data").item();
    ASSERT_EQ(get_type_id(binary),LMD_TYPE_BINARY);ASSERT_GE(offset,0);
    ASSERT_GE(binary_length(binary.get_binary()),(size_t)offset+8);
    EXPECT_EQ(memcmp(binary_data(binary.get_binary())+offset,"\x89PNG\r\n\x1a\n",8),0);
    auto before=ElementReader(source->root).findChildElement("resources").findChildElement("texture").get_attr("src").cstring();
    auto after=ElementReader(again->root).findChildElement("resources").findChildElement("texture").get_attr("src").cstring();
    ASSERT_NE(before,nullptr);ASSERT_NE(after,nullptr);EXPECT_STREQ(before,after);
}

TEST_F(ModelInputTest, GlbExportEmbedsJpegDataUri) {
    const uint8_t pixel[]={255,32,16};
    ImagePixelView view={pixel,sizeof(pixel),sizeof(pixel),1,1,3,false};
    ImageEncodeOptions options;image_encode_options_init(&options,IMAGE_CODEC_JPEG);
    ImageEncoded jpeg={};ImageError image_error={};
    ASSERT_EQ(image_encode_to_memory(nullptr,&view,&options,&jpeg,&image_error),IMAGE_OK)<<image_error.message;
    char* encoded=base64_encode_alloc(jpeg.data,jpeg.length,BASE64_STD);ASSERT_NE(encoded,nullptr);
    const char* original="data:image/png;base64,AAAA";const char* at=strstr(textured_extension_model,original);ASSERT_NE(at,nullptr);
    StrBuf* model=strbuf_new();strbuf_append_str_n(model,textured_extension_model,at-textured_extension_model);
    strbuf_append_str(model,"data:image/jpeg;base64,");strbuf_append_str(model,encoded);
    strbuf_append_str(model,at+strlen(original));mem_free(encoded);image_free(jpeg.data);
    Input* source=parse(model->str,"scene3d-asset","jpeg.gltf");strbuf_free(model);
    ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    StrBuf* output=strbuf_new();const char* error=nullptr;
    ASSERT_TRUE(format_gltf_bytes(source->root,true,output,&error))<<error;
    Input* document=parse(output->str,"glb-document","jpeg.glb",output->length);strbuf_free(output);
    ASSERT_NE(document,nullptr);ASSERT_FALSE(document->parse_failed)<<document->parse_error_message;
    auto image=ElementReader(document->root).get_attr("json").asMap().get("images").asArray().get(0).asMap();
    EXPECT_STREQ(image.get("mimeType").cstring(),"image/jpeg");EXPECT_TRUE(image.get("uri").isNull());
    EXPECT_TRUE(image.get("bufferView").isInt());
}

TEST_F(ModelInputTest, GlbExportRejectsMalformedEmbeddedImageData) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder builder(owner);
    Item texture=builder.element("texture").attr("id","bad").attr("src","data:image/png;base64,@@@@").final();
    Item resources=builder.element("resources").child(texture).final();
    Item geometry=builder.element("geometry").attr("type","box").final();
    Item material=builder.element("material").attr("type","basic").attr("texture","bad").final();
    Item mesh=builder.element("mesh").child(geometry).child(material).final();
    Item scene=builder.element("scene").child(resources).child(mesh).final();
    StrBuf* output=strbuf_new();const char* error=nullptr;
    EXPECT_FALSE(format_gltf_bytes(scene,true,output,&error));
    ASSERT_NE(error,nullptr);EXPECT_NE(strstr(error,"invalid embedded texture"),nullptr);
    strbuf_free(output);
}

TEST_F(ModelInputTest, GltfExportRoundTripsNodeTransformAnimation) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double times[]={0,2},positions[]={0,0,0,2,4,6},tangents[]={0,1,0,1,0,0};
    const double rotations[]={0,0,0,1,0,0.7071067811865476,0,0.7071067811865476};
    const double scales[]={1,1,1,2,2,2};
    Item position=b.element("keyframe-track").attr("path","cube.position").attr("type","vector")
        .attr("interpolation","hermite").attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,positions,6))
        .attr("in-tangents",model_numbers(b,tangents,6)).attr("out-tangents",model_numbers(b,tangents,6)).final();
    Item rotation=b.element("keyframe-track").attr("path","cube.quaternion").attr("type","quaternion")
        .attr("interpolation","linear").attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,rotations,8)).final();
    Item scale=b.element("keyframe-track").attr("path","cube.scale").attr("type","vector")
        .attr("interpolation","discrete").attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,scales,6)).final();
    Item clip=b.element("animation-clip").attr("id","move").child(position).child(rotation).child(scale).final();
    Item node=b.element("group").attr("id","cube").final();
    // the clip precedes its node so the exporter must resolve paths after traversal.
    Item scene=b.element("scene").child(clip).child(node).final();
    for(bool binary:{false,true}) {
        StrBuf* output=strbuf_new();const char* error=nullptr;
        ASSERT_TRUE(format_gltf_bytes(scene,binary,output,&error))<<error;
        Input* parsed=parse(output->str,"scene3d-asset",binary?"motion.glb":"motion.gltf",output->length);
        strbuf_free(output);ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
        lam::ArrayList<ElementReader> clips;model_elements(ElementReader(parsed->root),"animation-clip",&clips);
        ASSERT_EQ(clips.size(),1u);EXPECT_STREQ(clips[0].get_attr("label").cstring(),"move");
        ASSERT_EQ(clips[0].childCount(),3);
        auto first=clips[0].childAt(0).asElement();
        EXPECT_STREQ(first.get_attr("interpolation").cstring(),"hermite");
        EXPECT_DOUBLE_EQ(first.get_attr("times").asArray().get(1).asFloat(),2);
        EXPECT_DOUBLE_EQ(first.get_attr("values").asArray().get(5).asFloat(),6);
        EXPECT_DOUBLE_EQ(first.get_attr("in-tangents").asArray().get(1).asFloat(),1);
        EXPECT_STREQ(clips[0].childAt(1).asElement().get_attr("interpolation").cstring(),"linear");
        EXPECT_STREQ(clips[0].childAt(2).asElement().get_attr("interpolation").cstring(),"discrete");
    }
}

TEST_F(ModelInputTest, GltfExportRejectsInvalidNodeAnimationTracks) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double times[]={0,2},close_times[]={1,1.000000001},values[]={0,0,0,1,1,1};
    const double bad_quaternion[]={0,0,0,0,0,0,0,1};
    const double matrix[]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    auto track=[&](const char* path,const char* kind,Item ts,Item vs) {
        return b.element("keyframe-track").attr("path",path).attr("type",kind).attr("times",ts).attr("values",vs).final();
    };
    auto reject=[&](Item first,Item target,Item second,const char* reason) {
        auto clip=b.element("animation-clip");clip.child(first);if(get_type_id(second)!=LMD_TYPE_NULL) clip.child(second);
        Item scene=b.element("scene").child(clip.final()).child(target).final();
        StrBuf* output=strbuf_new();const char* error=nullptr;
        EXPECT_FALSE(format_gltf_bytes(scene,true,output,&error));
        ASSERT_NE(error,nullptr);EXPECT_NE(strstr(error,reason),nullptr);strbuf_free(output);
    };
    Item ts=model_numbers(b,times,2),vs=model_numbers(b,values,6),node=b.element("group").attr("id","cube").final();
    Item valid=track("cube.position","vector",ts,vs);
    reject(track("missing.position","vector",ts,vs),node,ItemNull,"target");
    reject(track("cube.color","vector",ts,vs),node,ItemNull,"property");
    reject(valid,node,valid,"duplicate");
    reject(valid,b.element("group").attr("id","cube").attr("matrix",model_numbers(b,matrix,16)).final(),ItemNull,"matrix");
    reject(track("cube.position","vector",model_numbers(b,close_times,2),vs),node,ItemNull,"float32");
    reject(track("cube.quaternion","quaternion",ts,model_numbers(b,bad_quaternion,8)),node,ItemNull,"normalized");
}

TEST_F(ModelInputTest, GltfExportRoundTripsMorphTargetsAndWeightAnimation) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},delta[]={0,0,0,0,0,1,0,0,0, 0,0,0,0,0,2,0,0,0};
    const double initial[]={0.25,0.5},times[]={0,1},weights[]={0,0.25,1,0.75},tangents[]={0,0.5,0.25,0};
    Item geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("morph-positions",model_numbers(b,delta,18)).final();
    Item material=b.element("material").attr("type","basic").final();
    Item mesh=b.element("mesh").attr("id","face").attr("morph-weights",model_numbers(b,initial,2)).child(geometry).child(material).final();
    Item track=b.element("keyframe-track").attr("path","face.morph-weights").attr("type","vector")
        .attr("interpolation","hermite").attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,weights,4))
        .attr("in-tangents",model_numbers(b,tangents,4)).attr("out-tangents",model_numbers(b,tangents,4)).final();
    Item clip=b.element("animation-clip").attr("id","expression").child(track).final();
    Item scene=b.element("scene").child(mesh).child(clip).final();
    for(bool binary:{false,true}) {
        StrBuf* output=strbuf_new();const char* error=nullptr;
        ASSERT_TRUE(format_gltf_bytes(scene,binary,output,&error))<<error;
        Input* parsed=parse(output->str,"scene3d-asset",binary?"morph.glb":"morph.gltf",output->length);
        strbuf_free(output);ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
        lam::ArrayList<ElementReader> geometries,meshes,clips;
        model_elements(ElementReader(parsed->root),"geometry",&geometries);
        model_elements(ElementReader(parsed->root),"mesh",&meshes);
        model_elements(ElementReader(parsed->root),"animation-clip",&clips);
        ASSERT_EQ(geometries.size(),1u);ASSERT_EQ(meshes.size(),1u);ASSERT_EQ(clips.size(),1u);
        EXPECT_DOUBLE_EQ(geometries[0].get_attr("morph-positions").asArray().get(5).asFloat(),1);
        EXPECT_DOUBLE_EQ(geometries[0].get_attr("morph-positions").asArray().get(14).asFloat(),2);
        EXPECT_DOUBLE_EQ(meshes[0].get_attr("morph-weights").asArray().get(0).asFloat(),0.25);
        EXPECT_DOUBLE_EQ(meshes[0].get_attr("morph-weights").asArray().get(1).asFloat(),0.5);
        ASSERT_EQ(clips[0].childCount(),1);
        auto result=clips[0].childAt(0).asElement();
        EXPECT_NE(strstr(result.get_attr("path").cstring(),".morph-weights"),nullptr);
        EXPECT_STREQ(result.get_attr("interpolation").cstring(),"hermite");
        EXPECT_DOUBLE_EQ(result.get_attr("values").asArray().get(3).asFloat(),0.75);
        EXPECT_DOUBLE_EQ(result.get_attr("in-tangents").asArray().get(1).asFloat(),0.5);
    }
}

TEST_F(ModelInputTest, GltfExportPreservesMultipleMorphTargetsAndWeightTracks) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0};
    const double delta[]={0,0,0,0,0,1,0,0,0, 0,0,0,0,0,2,0,0,0, 0,0,0,0,0,3,0,0,0};
    const double weights[]={0.1,0.2,0.3},times[]={0,1},animated[]={0,0,0,1,0.5,0.25};
    Item geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("morph-positions",model_numbers(b,delta,27)).final();
    Item material=b.element("material").attr("type","basic").final();
    Item mesh=b.element("mesh").attr("id","face").attr("morph-weights",model_numbers(b,weights,3)).child(geometry).child(material).final();
    Item track=b.element("keyframe-track").attr("path","face.morph-weights").attr("type","vector")
        .attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,animated,6)).final();
    Item scene=b.element("scene").child(mesh).child(b.element("animation-clip").child(track).final()).final();
    StrBuf* output=strbuf_new();const char* error=nullptr;
    ASSERT_TRUE(format_gltf_bytes(scene,true,output,&error)) << (error?error:"");
    Input* projected=parse(output->str,"scene3d-asset","many-morphs.glb",output->length);
    ASSERT_NE(projected,nullptr);ASSERT_FALSE(projected->parse_failed)<<projected->parse_error_message;
    lam::ArrayList<ElementReader> projected_meshes,projected_geometry,projected_clips;
    model_elements(ElementReader(projected->root),"mesh",&projected_meshes);
    model_elements(ElementReader(projected->root),"geometry",&projected_geometry);
    model_elements(ElementReader(projected->root),"animation-clip",&projected_clips);
    ASSERT_EQ(projected_meshes.size(),1u);ASSERT_EQ(projected_geometry.size(),1u);ASSERT_EQ(projected_clips.size(),1u);
    EXPECT_EQ(projected_meshes[0].get_attr("morph-weights").asArray().length(),3);
    EXPECT_DOUBLE_EQ(projected_geometry[0].get_attr("morph-positions").asArray().get(23).asFloat(),3);
    ASSERT_EQ(projected_clips[0].childCount(),1);
    EXPECT_DOUBLE_EQ(projected_clips[0].childAt(0).asElement().get_attr("values").asArray().get(5).asFloat(),.25);
    Input* parsed=parse(output->str,"glb-document","many-morphs.glb",output->length);strbuf_free(output);
    ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
    MapReader json=ElementReader(parsed->root).get_attr("json").asMap();
    ArrayReader targets=json.get("meshes").asArray().get(0).asMap().get("primitives").asArray().get(0).asMap().get("targets").asArray();
    ASSERT_EQ(targets.length(),3);
    EXPECT_NE(targets.get(0).asMap().get("POSITION").asInt(),targets.get(2).asMap().get("POSITION").asInt());
    auto sampler=json.get("animations").asArray().get(0).asMap().get("samplers").asArray().get(0).asMap();
    int accessor=sampler.get("output").asInt();
    EXPECT_EQ(json.get("accessors").asArray().get(accessor).asMap().get("count").asInt(),6);
}

TEST_F(ModelInputTest, GltfExportAcceptsAvatarSizedMorphSets) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0};
    // The upstream VRM twist sample has 57 face targets.
    double deltas[57*9]={},weights[57]={},animated[57*2]={},times[]={0,1};
    for(unsigned i=0;i<57;i++) deltas[i*9+2]=(double)i/57;
    animated[57*2-1]=.75;
    Item material=b.element("material").attr("type","basic").final();
    Item geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("morph-positions",model_numbers(b,deltas,57*9)).final();
    Item other_geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("morph-positions",model_numbers(b,deltas,9)).final();
    Item other=b.element("mesh").attr("morph-weights",model_numbers(b,weights,1)).child(other_geometry).child(material).final();
    Item mesh=b.element("mesh").attr("id","avatar-face").attr("morph-weights",model_numbers(b,weights,57)).child(geometry).child(material).final();
    Item track=b.element("keyframe-track").attr("path","avatar-face.morph-weights").attr("type","vector")
        .attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,animated,57*2)).final();
    Item clip=b.element("animation-clip").child(track).final();
    StrBuf* output=strbuf_new();const char* error=nullptr;
    ASSERT_TRUE(format_gltf_bytes(b.element("scene").child(other).child(mesh).child(clip).final(),true,output,&error)) << (error?error:"");
    Input* projected=parse(output->str,"scene3d-asset","avatar-morphs.glb",output->length);
    ASSERT_NE(projected,nullptr);ASSERT_FALSE(projected->parse_failed)<<projected->parse_error_message;
    lam::ArrayList<ElementReader> projected_meshes,projected_geometry,projected_clips;
    model_elements(ElementReader(projected->root),"mesh",&projected_meshes);
    model_elements(ElementReader(projected->root),"geometry",&projected_geometry);
    model_elements(ElementReader(projected->root),"animation-clip",&projected_clips);
    ASSERT_EQ(projected_meshes.size(),2u);ASSERT_EQ(projected_geometry.size(),2u);
    EXPECT_EQ(projected_meshes[1].get_attr("morph-weights").asArray().length(),57);
    EXPECT_NEAR(projected_geometry[1].get_attr("morph-positions").asArray().get(56*9+2).asFloat(),56.0/57,1e-6);
    ASSERT_EQ(projected_clips.size(),1u);ASSERT_EQ(projected_clips[0].childCount(),1);
    EXPECT_DOUBLE_EQ(projected_clips[0].childAt(0).asElement().get_attr("values").asArray().get(113).asFloat(),.75);
    Input* parsed=parse(output->str,"glb-document","avatar-morphs.glb",output->length);strbuf_free(output);
    ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
    MapReader json=ElementReader(parsed->root).get_attr("json").asMap();
    auto targets=json.get("meshes").asArray().get(1).asMap().get("primitives").asArray().get(0).asMap().get("targets").asArray();
    EXPECT_EQ(targets.length(),57);
    EXPECT_NE(targets.get(0).asMap().get("POSITION").asInt(),targets.get(56).asMap().get("POSITION").asInt());
    auto other_targets=json.get("meshes").asArray().get(0).asMap().get("primitives").asArray().get(0).asMap().get("targets").asArray();
    ASSERT_EQ(other_targets.length(),1);
    EXPECT_NE(other_targets.get(0).asMap().get("POSITION").asInt(),targets.get(0).asMap().get("POSITION").asInt());
}

TEST_F(ModelInputTest, GltfExportRejectsInvalidMorphData) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},delta[]={0,0,0,0,0,1,0,0,0};
    const double weights[]={0.25,0.75},matrix[]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    Item material=b.element("material").attr("type","basic").final();
    auto geometry=[&](size_t count) {
        return b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
            .attr("morph-positions",model_numbers(b,delta,count)).final();
    };
    auto reject=[&](Item mesh,const char* reason) {
        Item scene=b.element("scene").child(mesh).final();StrBuf* output=strbuf_new();const char* error=nullptr;
        EXPECT_FALSE(format_gltf_bytes(scene,true,output,&error));ASSERT_NE(error,nullptr);
        EXPECT_NE(strstr(error,reason),nullptr);strbuf_free(output);
    };
    reject(b.element("mesh").child(geometry(3)).child(material).final(),"component counts");
    reject(b.element("mesh").attr("morph-weights",model_numbers(b,weights,2)).child(geometry(9)).child(material).final(),"morph weights");
    reject(b.element("mesh").attr("instances",model_numbers(b,matrix,16)).child(geometry(9)).child(material).final(),"instanced morph");
}

TEST_F(ModelInputTest, GltfExportChecksFloat32GeometryAndNormalizesLargeNormals) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},huge_positions[]={0,0,0,1e100,0,0,0,1,0};
    const double normals[]={1e25,0,0,1e25,0,0,1e25,0,0},uvs[]={0,0,1e100,0,0,1};
    const double huge_size[]={1e100,1,1},tiny_size[]={1e-100,1,1};
    Item material=b.element("material").attr("type","basic").final();
    auto scene=[&](Item geometry) {
        return b.element("scene").child(b.element("mesh").child(geometry).child(material).final()).final();
    };
    auto reject=[&](Item geometry) {
        for(bool binary:{false,true}) {
            StrBuf* output=strbuf_new();const char* reason=nullptr;
            EXPECT_FALSE(format_gltf_bytes(scene(geometry),binary,output,&reason));
            ASSERT_NE(reason,nullptr);EXPECT_NE(strstr(reason,"float range"),nullptr);strbuf_free(output);
        }
    };
    reject(b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,huge_positions,9))
        .attr("normals",model_numbers(b,normals,9)).final());
    reject(b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("normals",model_numbers(b,normals,9)).attr("uvs",model_numbers(b,uvs,6)).final());
    reject(b.element("geometry").attr("type","box").attr("size",model_numbers(b,huge_size,3)).final());
    reject(b.element("geometry").attr("type","box").attr("size",model_numbers(b,tiny_size,3)).final());
    Item shape=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("normals",model_numbers(b,normals,9)).final();
    StrBuf* output=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(scene(shape),true,output,&reason))<<(reason?reason:"");
    Input* imported=parse(output->str,"scene3d-asset","large-normal.glb",output->length);strbuf_free(output);
    ASSERT_NE(imported,nullptr);ASSERT_FALSE(imported->parse_failed)<<imported->parse_error_message;
    lam::ArrayList<ElementReader> geometries;model_elements(ElementReader(imported->root),"geometry",&geometries);
    ASSERT_EQ(geometries.size(),1u);
    EXPECT_DOUBLE_EQ(geometries[0].get_attr("normals").asArray().get(0).asFloat(),1);
}

TEST_F(ModelInputTest, GltfExportRoundTripsRiggedAnimation) {
    Input* rigged = load_scene_asset("test/demo/scene3d/assets/loading/articulated.gltf");
    ASSERT_NE(rigged, nullptr); ASSERT_FALSE(rigged->parse_failed);
    for(bool binary:{false,true}) {
        StrBuf* out=strbuf_new();const char* error=nullptr;
        ASSERT_TRUE(format_gltf_bytes(rigged->root,binary,out,&error))<<error;
        Input* parsed=parse(out->str,"scene3d-asset",binary?"rig.glb":"rig.gltf",out->length);
        strbuf_free(out);ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
        lam::ArrayList<ElementReader> geometry,meshes,skeletons,clips;
        model_elements(ElementReader(parsed->root),"geometry",&geometry);
        model_elements(ElementReader(parsed->root),"mesh",&meshes);
        model_elements(ElementReader(parsed->root),"skeleton",&skeletons);
        model_elements(ElementReader(parsed->root),"animation-clip",&clips);
        ASSERT_EQ(skeletons.size(),1u);ASSERT_EQ(clips.size(),1u);
        bool skinned=false,morphed=false;
        for(auto& value:geometry) {
            skinned|=!value.get_attr("skin-indices").isNull()&&!value.get_attr("skin-weights").isNull();
            morphed|=!value.get_attr("morph-positions").isNull();
        }
        EXPECT_TRUE(skinned);EXPECT_TRUE(morphed);
        EXPECT_GT(clips[0].childCount(),0);
        bool bound=false;for(auto& mesh:meshes) bound|=!mesh.get_attr("skeleton").isNull();
        EXPECT_TRUE(bound);
    }
}

TEST_F(ModelInputTest, GltfExportRejectsInvalidSkinBindings) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},joints[]={0,0,0,0,0,0,0,0,0,0,0,0};
    const double bad_joints[]={2,0,0,0,0,0,0,0,0,0,0,0},weights[]={1,0,0,0,1,0,0,0,1,0,0,0};
    const double bad_weights[]={0.5,0,0,0,1,0,0,0,1,0,0,0};
    const double identity[]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    const double rounded_singular[]={1,1,0,0,1,1.000000001,0,0,0,0,1,0,0,0,0,1};
    auto geometry=[&](const double* indices,const double* amounts) {
        return b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
            .attr("skin-indices",model_numbers(b,indices,12)).attr("skin-weights",model_numbers(b,amounts,12)).final();
    };
    auto skeleton=[&](bool authored) {
        auto bone=b.element("bone");bone.attr("id","joint");
        if(authored) bone.attr("inverse-bind-matrix",model_numbers(b,identity,16));
        return b.element("skeleton").attr("id","rig").child(bone.final()).final();
    };
    auto reject=[&](Item shape,Item rig,const char* name,const char* reason) {
        Item material=b.element("material").attr("type","basic").final();
        Item mesh=b.element("mesh").attr("skeleton",name).child(shape).child(material).final();
        Item scene=b.element("scene").child(mesh).child(rig).final();
        StrBuf* output=strbuf_new();const char* error=nullptr;
        EXPECT_FALSE(format_gltf_bytes(scene,true,output,&error));ASSERT_NE(error,nullptr);
        EXPECT_NE(strstr(error,reason),nullptr);strbuf_free(output);
    };
    reject(geometry(bad_joints,weights),skeleton(true),"rig","exceeds skeleton");
    reject(geometry(joints,bad_weights),skeleton(true),"rig","sum to one");
    reject(geometry(joints,weights),skeleton(true),"missing","one skeleton");
    Item rounded_bone=b.element("bone").attr("inverse-bind-matrix",model_numbers(b,rounded_singular,16)).final();
    Item rounded_rig=b.element("skeleton").attr("id","rig").child(rounded_bone).final();
    reject(geometry(joints,weights),rounded_rig,"rig","invertible");
    const double singular[]={0,1,1};
    Item singular_bone=b.element("bone").attr("scale",model_numbers(b,singular,3)).final();
    Item singular_rig=b.element("skeleton").attr("id","rig").child(singular_bone).final();
    reject(geometry(joints,weights),singular_rig,"rig","invertible");
}

TEST_F(ModelInputTest, GltfExportInfersBindFromMeshAndBoneWorldTransforms) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},indices[]={0,0,0,0,0,0,0,0,0,0,0,0};
    const double weights[]={1,0,0,0,1,0,0,0,1,0,0,0},root_pos[]={10,0,0},rig_pos[]={0,2,0};
    const double bone_pos[]={1,0,0},mesh_group_pos[]={0,0,3},mesh_pos[]={2,0,0};
    Item geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("skin-indices",model_numbers(b,indices,12)).attr("skin-weights",model_numbers(b,weights,12)).final();
    Item material=b.element("material").attr("type","basic").final();
    Item mesh=b.element("mesh").attr("skeleton","rig").attr("position",model_numbers(b,mesh_pos,3))
        .child(geometry).child(material).final();
    Item bone=b.element("bone").attr("position",model_numbers(b,bone_pos,3)).final();
    Item rig=b.element("skeleton").attr("id","rig").attr("position",model_numbers(b,rig_pos,3)).child(bone).final();
    Item group=b.element("group").attr("position",model_numbers(b,mesh_group_pos,3)).child(mesh).final();
    Item scene=b.element("scene").attr("position",model_numbers(b,root_pos,3)).child(rig).child(group).final();
    auto check=[&](Item value,unsigned skin_index,const float* expected) {
        StrBuf* bytes=strbuf_new();const char* reason=nullptr;
        ASSERT_TRUE(format_gltf_bytes(value,true,bytes,&reason))<<(reason?reason:"");
        Input* document=parse(bytes->str,"glb-document","inferred.glb",bytes->length);strbuf_free(bytes);
        ASSERT_NE(document,nullptr);ASSERT_FALSE(document->parse_failed)<<document->parse_error_message;
        ElementReader root(document->root);MapReader json=root.get_attr("json").asMap();
        int accessor=json.get("skins").asArray().get(skin_index).asMap().get("inverseBindMatrices").asInt();
        int view=json.get("accessors").asArray().get(accessor).asMap().get("bufferView").asInt();
        size_t offset=json.get("bufferViews").asArray().get(view).asMap().get("byteOffset").asInt();
        Item bin=root.childAt(0).asElement().get_attr("data").item();
        ASSERT_EQ(get_type_id(bin),LMD_TYPE_BINARY);ASSERT_GE(binary_length(bin.get_binary()),offset+64);
        float matrix[16];memcpy(matrix,binary_data(bin.get_binary())+offset,sizeof(matrix));
        for(unsigned i=0;i<16;i++) EXPECT_NEAR(matrix[i],expected[i],1e-5)<<i;
    };
    const float translation[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 1,-2,3,1};
    check(scene,0,translation);
    const double quaternion[]={0,0,0.7071067811865476,0.7071067811865476},scale[]={2,1,1};
    Item rotated=b.element("bone").attr("quaternion",model_numbers(b,quaternion,4))
        .attr("scale",model_numbers(b,scale,3)).final();
    Item rotated_rig=b.element("skeleton").attr("id","rig").child(rotated).final();
    Item rotated_scene=b.element("scene").child(rotated_rig).child(mesh).final();
    const float rotated_bind[]={0,-1,0,0, .5,0,0,0, 0,0,1,0, 0,-2,0,1};
    check(rotated_scene,0,rotated_bind);
    const double other_pos[]={3,0,0};
    Item other=b.element("mesh").attr("skeleton","rig").attr("position",model_numbers(b,other_pos,3))
        .child(geometry).child(material).final();
    Item shared=b.element("scene").child(rig).child(mesh).child(other).final();
    const float first_bind[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 1,-2,0,1};
    const float second_bind[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 2,-2,0,1};
    check(shared,0,first_bind);check(shared,1,second_bind);
    // equal binds on one skeleton share a skin, which keeps many-mesh figures inside the loader's skin quota.
    auto crowd=b.element("scene");crowd.child(rig).child(other);
    for(unsigned i=0;i<17;i++) crowd.child(mesh);
    StrBuf* bytes=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(crowd.final(),true,bytes,&reason))<<(reason?reason:"");
    Input* parsed=parse(bytes->str,"scene3d-asset","crowd.glb",bytes->length);strbuf_free(bytes);
    ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
    lam::ArrayList<ElementReader> meshes,skeletons;
    model_elements(ElementReader(parsed->root),"mesh",&meshes);
    model_elements(ElementReader(parsed->root),"skeleton",&skeletons);
    EXPECT_EQ(meshes.size(),18u);EXPECT_EQ(skeletons.size(),2u);
}

TEST_F(ModelInputTest, GltfExportRoundTripsSkinAtBoneLimit) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,0,1,0},indices[]={0,0,0,0,0,0,0,0,0,0,0,0};
    const double weights[]={1,0,0,0,1,0,0,0,1,0,0,0};
    const double times[]={0,1},translation[]={0,0,0,1,0,0};
    auto skeleton=b.element("skeleton");skeleton.attr("id","rig");
    for(unsigned i=0;i<SCENE3D_SKIN_BONE_LIMIT;i++) skeleton.child(b.element("bone").final());
    Item geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,9))
        .attr("skin-indices",model_numbers(b,indices,12)).attr("skin-weights",model_numbers(b,weights,12)).final();
    Item material=b.element("material").attr("type","basic").final();
    Item mesh=b.element("mesh").attr("skeleton","rig").child(geometry).child(material).final();
    Item track=b.element("keyframe-track").attr("path","rig.position").attr("type","vector")
        .attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,translation,6)).final();
    Item clip=b.element("animation-clip").attr("id","move-rig").child(track).final();
    Item scene=b.element("scene").child(skeleton.final()).child(mesh).child(clip).final();
    StrBuf* output=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(scene,true,output,&reason))<<(reason?reason:"");
    Input* parsed=parse(output->str,"scene3d-asset","bone-limit.glb",output->length);strbuf_free(output);
    ASSERT_NE(parsed,nullptr);ASSERT_FALSE(parsed->parse_failed)<<parsed->parse_error_message;
    lam::ArrayList<ElementReader> bones,groups,tracks;
    model_elements(ElementReader(parsed->root),"bone",&bones);
    model_elements(ElementReader(parsed->root),"bone-group",&groups);
    model_elements(ElementReader(parsed->root),"keyframe-track",&tracks);
    EXPECT_EQ(bones.size(),SCENE3D_SKIN_BONE_LIMIT);EXPECT_EQ(groups.size(),1u);
    bool animated_group=false;
    for(auto& item:tracks) {
        const char* path=item.get_attr("path").cstring();
        animated_group|=path&&strstr(path,"asset-rig-0-node-")&&strstr(path,".position");
    }
    EXPECT_TRUE(animated_group);
    StrBuf* reexport=strbuf_new();reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(parsed->root,true,reexport,&reason))<<(reason?reason:"");
    Input* again=parse(reexport->str,"scene3d-asset","bone-limit-again.glb",reexport->length);strbuf_free(reexport);
    ASSERT_NE(again,nullptr);ASSERT_FALSE(again->parse_failed)<<again->parse_error_message;
}

TEST_F(ModelInputTest, GltfExportPreservesSceneRootTransform) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double position[]={3,4,5},times[]={0,1},values[]={3,4,5,6,7,8};
    Item geometry=b.element("geometry").attr("type","box").final();
    Item material=b.element("material").attr("type","basic").final();
    Item mesh=b.element("mesh").child(geometry).child(material).final();
    Item track=b.element("keyframe-track").attr("path","root.position").attr("type","vector")
        .attr("times",model_numbers(b,times,2)).attr("values",model_numbers(b,values,6)).final();
    Item clip=b.element("animation-clip").attr("id","root-move").child(track).final();
    Item scene=b.element("scene").attr("id","root").attr("position",model_numbers(b,position,3)).child(mesh).child(clip).final();
    StrBuf* out=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(scene,false,out,&reason))<<(reason?reason:"");
    Input* json=parse(out->str,"json");strbuf_free(out);
    ASSERT_NE(json,nullptr);ASSERT_FALSE(json->parse_failed);
    MapReader document=ItemReader(json->root.to_const()).asMap();
    int root=document.get("scenes").asArray().get(0).asMap().get("nodes").asArray().get(0).asInt();
    ArrayReader translation=document.get("nodes").asArray().get(root).asMap().get("translation").asArray();
    ASSERT_EQ(translation.length(),3);EXPECT_EQ(translation.get(0).asInt(),3);
    EXPECT_EQ(translation.get(1).asInt(),4);EXPECT_EQ(translation.get(2).asInt(),5);
    EXPECT_EQ(document.get("animations").asArray().get(0).asMap().get("channels").asArray().get(0)
        .asMap().get("target").asMap().get("node").asInt(),root);
}

TEST_F(ModelInputTest, GltfExportPreservesAnimationTrailingHold) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double times[]={0,1},values[]={0,0,0,1,2,3},in[]={0,0,0,2,0,0},out[]={1,0,0,3,0,0};
    Item track=b.element("keyframe-track").attr("path","node.position").attr("type","vector")
        .attr("interpolation","hermite").attr("times",model_numbers(b,times,2))
        .attr("values",model_numbers(b,values,6)).attr("in-tangents",model_numbers(b,in,6))
        .attr("out-tangents",model_numbers(b,out,6)).final();
    Item node=b.element("group").attr("id","node").final();
    auto scene=[&](double duration) {
        return b.element("scene").child(node).child(b.element("animation-clip").attr("id","hold")
            .attr("duration",duration).child(track).final()).final();
    };
    StrBuf* output=strbuf_new();const char* reason=nullptr;
    ASSERT_TRUE(format_gltf_bytes(scene(2),true,output,&reason))<<(reason?reason:"");
    Input* imported=parse(output->str,"scene3d-asset","hold.glb",output->length);strbuf_free(output);
    ASSERT_NE(imported,nullptr);ASSERT_FALSE(imported->parse_failed)<<imported->parse_error_message;
    lam::ArrayList<ElementReader> clips;model_elements(ElementReader(imported->root),"animation-clip",&clips);
    ASSERT_EQ(clips.size(),1u);EXPECT_DOUBLE_EQ(clips[0].get_attr("duration").asFloat(),2);
    ASSERT_EQ(clips[0].childCount(),1);ElementReader result=clips[0].childAt(0).asElement();
    ArrayReader result_times=result.get_attr("times").asArray(),result_values=result.get_attr("values").asArray();
    ArrayReader incoming=result.get_attr("in-tangents").asArray(),outgoing=result.get_attr("out-tangents").asArray();
    ASSERT_EQ(result_times.length(),3);EXPECT_DOUBLE_EQ(result_times.get(2).asFloat(),2);
    EXPECT_DOUBLE_EQ(result_values.get(6).asFloat(),1);EXPECT_DOUBLE_EQ(incoming.get(3).asFloat(),2);
    EXPECT_DOUBLE_EQ(outgoing.get(3).asFloat(),0);EXPECT_DOUBLE_EQ(incoming.get(6).asFloat(),0);
    StrBuf* rejected=strbuf_new();reason=nullptr;
    EXPECT_FALSE(format_gltf_bytes(scene(.5),true,rejected,&reason));ASSERT_NE(reason,nullptr);
    EXPECT_NE(strstr(reason,"duration"),nullptr);strbuf_free(rejected);
}

TEST_F(ModelInputTest, SceneAssetKeepsIndependentUvsRgbaCamerasAndStaticRoundTrips) {
    Input* input=load_scene_asset("test/scene3d/assets/fidelity/model.gltf");
    ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    auto check=[&](Input* parsed) {
        ElementReader root(parsed->root);lam::ArrayList<ElementReader> geometries,textures,cameras;
        model_elements(root,"geometry",&geometries);model_elements(root,"texture",&textures);model_elements(root,"camera",&cameras);
        ASSERT_EQ(geometries.size(),1u);ASSERT_EQ(textures.size(),3u);ASSERT_EQ(cameras.size(),3u);
        auto g=geometries[0];auto uv=g.get_attr("uvs").asArray(),uv1=g.get_attr("uvs1").asArray(),color=g.get_attr("colors").asArray();
        ASSERT_EQ(uv.length(),8);ASSERT_EQ(uv1.length(),8);ASSERT_EQ(color.length(),16);
        EXPECT_NEAR(uv.get(1).asFloat(),0,1e-6);EXPECT_NEAR(uv1.get(0).asFloat(),.75,1e-6);EXPECT_NEAR(uv1.get(1).asFloat(),.75,1e-6);
        for(unsigned i=0;i<4;i++) EXPECT_NEAR(color.get(i*4+3).asFloat(),.5,1e-6);
        const double expected[][6]={{0,1,0,-1,0,1},{0,-1,1,-1,0,0}};
        for(unsigned i=0;i<2;i++) {
            auto matrix=textures[i].get_attr("uv-transform").asArray();ASSERT_EQ(matrix.length(),6);
            for(unsigned j=0;j<6;j++) EXPECT_NEAR(matrix.get(j).asFloat(),expected[i][j],1e-6);
        }
        EXPECT_EQ(textures[2].get_attr("uv-set").asFloat(),1);
        EXPECT_STREQ(cameras[0].get_attr("type").cstring(),"perspective");EXPECT_NEAR(cameras[0].get_attr("fov").asFloat(),90,1e-6);
        EXPECT_STREQ(cameras[1].get_attr("type").cstring(),"orthographic");EXPECT_NEAR(cameras[1].get_attr("near").asFloat(),0,1e-6);
        EXPECT_NEAR(cameras[1].get_attr("view_height").asFloat(),4,1e-6);EXPECT_TRUE(cameras[2].get_attr("infinite-far").asBool());
    };
    static_roundtrips(input,check);
}

TEST_F(ModelInputTest, SceneAssetRejectsAbsentUvSetsAndInvalidCameras) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);Url* cwd=get_current_dir();
    Input* raw=input_from_url(b.createString("test/scene3d/assets/fidelity/model.gltf"),b.createString("text"),nullptr,cwd);url_destroy(cwd);
    ASSERT_NE(raw,nullptr);const char* source=raw->root.get_string()->chars;
    const char* pbr=strstr(source,"\"pbrMetallicRoughness\"");ASSERT_NE(pbr,nullptr);
    StrBuf* masked=strbuf_new();strbuf_append_str_n(masked,source,pbr-source);strbuf_append_str(masked,"\"alphaMode\":\"MASK\",\"alphaCutoff\":0.4,");strbuf_append_str(masked,pbr);
    Input* mask=parse(masked->str,"scene3d-asset","mask.gltf");strbuf_free(masked);ASSERT_NE(mask,nullptr);ASSERT_FALSE(mask->parse_failed)<<mask->parse_error_message;
    ElementReader material=ElementReader(mask->root).findChildElement("resources").findChildElement("material");
    EXPECT_DOUBLE_EQ(material.get_attr("opacity").asFloat(),.5);EXPECT_DOUBLE_EQ(material.get_attr("alpha-cutoff").asFloat(),.4);
    const ModelMutation cases[]={{"\"TEXCOORD_1\": 3","\"TEXCOORD_2\": 3"},{"\"texCoord\": 1","\"texCoord\": 2"},
        {"\"ymag\": 2","\"ymag\": 0"},{"\"yfov\": 1.5707963267948966","\"yfov\": 0"}};
    invalid_mutations(source,cases);
}

TEST_F(ModelInputTest, PhysicalExtensionsPreserveFactorsMapsAndCoordinateSelectors) {
    Input* source=load_scene_asset("test/scene3d/assets/fidelity/physical.gltf");ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    auto check=[&](Input* input) {
        ElementReader root(input->root),material=root.findChildElement("resources").findChildElement("material");
        EXPECT_STREQ(material.get_attr("type").cstring(),"physical");EXPECT_DOUBLE_EQ(material.get_attr("clearcoat").asFloat(),.75);
        EXPECT_DOUBLE_EQ(material.get_attr("clearcoat-roughness").asFloat(),.25);EXPECT_DOUBLE_EQ(material.get_attr("clearcoat-normal-scale").asFloat(),.4);
        EXPECT_STREQ(material.get_attr("sheen-color").cstring(),"#bc597c");EXPECT_DOUBLE_EQ(material.get_attr("sheen-roughness").asFloat(),.6);
        lam::ArrayList<ElementReader> textures;model_elements(root,"texture",&textures);ASSERT_EQ(textures.size(),8u);
        const char* keys[]={"clearcoat-texture","clearcoat-roughness-texture","clearcoat-normal-texture","sheen-color-texture","sheen-roughness-texture"};
        for(const char* key:keys) {
            const char* reference=material.get_attr(key).cstring();ASSERT_NE(reference,nullptr);bool found=false;
            for(auto& texture:textures) if(!strcmp(texture.get_attr("id").cstring(),reference)) {
                found=true;if(!strcmp(key,"clearcoat-roughness-texture")||!strcmp(key,"sheen-color-texture")) EXPECT_EQ(texture.get_attr("uv-set").asFloat(),1);
            }
            EXPECT_TRUE(found)<<key;
        }
    };
    static_roundtrips(source,check);
}

TEST_F(ModelInputTest, PhysicalExtensionsRejectMalformedFactorsAndMaps) {
    Input* file=load_scene_asset("test/scene3d/assets/fidelity/physical.gltf","text");
    ASSERT_NE(file,nullptr);const char* source=file->root.get_string()->chars;
    const ModelMutation cases[]={{"\"clearcoatFactor\": 0.75","\"clearcoatFactor\": 2"},{"\"sheenRoughnessFactor\": 0.6","\"sheenRoughnessFactor\": -1"},
        {R"("scale": 0.4)",R"("scale": "large")"},{"\"index\": 2","\"index\": 99"},
        {"\"sheenColorFactor\": [\n            0.5","\"sheenColorFactor\": [\n            \"red\""}};
    invalid_mutations(source,cases);
}

TEST_F(ModelInputTest, TransmissionVolumeAndIorPreserveTheirFactorsAndIndependentMaps) {
    Input* source=load_scene_asset("test/scene3d/assets/fidelity/glass.gltf");ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    auto check=[&](Input* input) {
        ElementReader root(input->root),m=root.findChildElement("resources").findChildElement("material");
        EXPECT_STREQ(m.get_attr("type").cstring(),"physical");EXPECT_DOUBLE_EQ(m.get_attr("transmission").asFloat(),.4);
        EXPECT_DOUBLE_EQ(m.get_attr("ior").asFloat(),1.4);EXPECT_DOUBLE_EQ(m.get_attr("thickness").asFloat(),.75);
        EXPECT_DOUBLE_EQ(m.get_attr("attenuation-distance").asFloat(),2);EXPECT_STREQ(m.get_attr("attenuation-color").cstring(),"#e7cb95");
        lam::ArrayList<ElementReader> textures;model_elements(root,"texture",&textures);EXPECT_EQ(textures.size(),10u);
        const char* keys[]={"transmission-texture","thickness-texture"};
        for(unsigned i=0;i<2;i++) {
            const char* id=m.get_attr(keys[i]).cstring();ASSERT_NE(id,nullptr);bool found=false;
            for(auto& texture:textures) if(!strcmp(texture.get_attr("id").cstring(),id)) {
                found=true;EXPECT_EQ(texture.get_attr("uv-set").asFloat(),i?0:1);EXPECT_EQ(texture.get_attr("uv-transform").asArray().length(),6);
            }
            EXPECT_TRUE(found);
        }
    };
    static_roundtrips(source,check);
}

TEST_F(ModelInputTest, TransmissionAndAlphaBlendSurviveGltfRoundTrips) {
    Input* file=load_scene_asset("test/scene3d/assets/fidelity/glass.gltf","text");ASSERT_NE(file,nullptr);
    const char* text=file->root.get_string()->chars;const char* field=strstr(text,"\"pbrMetallicRoughness\"");ASSERT_NE(field,nullptr);
    StrBuf* changed=strbuf_new();strbuf_append_str_n(changed,text,field-text);
    strbuf_append_str(changed,"\"alphaMode\": \"BLEND\", ");strbuf_append_str(changed,field);
    Input* source=parse(changed->str,"scene3d-asset","glass.gltf");strbuf_free(changed);
    ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    static_roundtrips(source,[](Input* input) {
        ElementReader root(input->root),material=root.findChildElement("resources").findChildElement("material");
        EXPECT_STREQ(material.get_attr("alpha-mode").cstring(),"blend");
        EXPECT_DOUBLE_EQ(material.get_attr("transmission").asFloat(),.4);
        EXPECT_NEAR(material.get_attr("opacity").asFloat(),.5,1e-6);
    });
}

TEST_F(ModelInputTest, TransmissionRejectsMalformedVolumeIorAndTextureProperties) {
    Input* file=load_scene_asset("test/scene3d/assets/fidelity/glass.gltf","text");ASSERT_NE(file,nullptr);
    const ModelMutation cases[]={
        {R"("transmissionFactor": 0.4)",R"("transmissionFactor": 1.1)"},
        {R"("ior": 1.4)",R"("ior": 0)"},{R"("ior": 1.4)",R"("ior": "glass")"},
        {R"("thicknessFactor": 0.75)",R"("thicknessFactor": -1)"},
        {R"("attenuationDistance": 2.0)",R"("attenuationDistance": 0)"},
        {R"("index": 2)",R"("index": 99)"}};
    invalid_mutations(file->root.get_string()->chars,cases);
}

TEST_F(ModelInputTest, PointAndLinePrimitivesKeepSourceCoordinatesAndShareTheirUnlitMaterial) {
    Input* source=load_scene_asset("test/scene3d/assets/fidelity/drawables.gltf");ASSERT_NE(source,nullptr);ASSERT_FALSE(source->parse_failed)<<source->parse_error_message;
    ElementReader root(source->root);lam::ArrayList<ElementReader> geometries;
    model_elements(root,"geometry",&geometries);ASSERT_EQ(geometries.size(),3u);
    const char* material=nullptr;
    for(const char* kind:{"points","line-segments","line"}) {
        lam::ArrayList<ElementReader> nodes;model_elements(root,kind,&nodes);ASSERT_EQ(nodes.size(),1u);
        const char* id=nodes[0].get_attr("material").cstring();ASSERT_NE(id,nullptr);
        if(material) EXPECT_STREQ(material,id);else material=id;
    }
    for(auto& g:geometries) {
        EXPECT_STREQ(g.get_attr("drawable-uvs").cstring(),"source");EXPECT_EQ(g.get_attr("positions").asArray().length(),12);
        EXPECT_TRUE(g.get_attr("normals").isNull());EXPECT_EQ(g.get_attr("uvs1").asArray().length(),8);
        EXPECT_NEAR(g.get_attr("uvs1").asArray().get(1).asFloat(),.75,1e-6);EXPECT_NEAR(g.get_attr("colors").asArray().get(3).asFloat(),.5,1e-6);
    }
    lam::ArrayList<ElementReader> materials;model_elements(root,"material",&materials);bool found=false;
    for(auto& m:materials) if(!strcmp(m.get_attr("id").cstring(),material)) {found=true;EXPECT_STREQ(m.get_attr("type").cstring(),"basic");EXPECT_FALSE(m.get_attr("texture").isNull());EXPECT_TRUE(m.get_attr("normal-texture").isNull());EXPECT_EQ(m.get_attr("gltf-material").asInt(),0);}
    EXPECT_TRUE(found);
    StrBuf* bytes=strbuf_new();const char* error=nullptr;EXPECT_FALSE(format_gltf_bytes(source->root,false,bytes,&error));ASSERT_NE(error,nullptr);EXPECT_NE(strstr(error,"styling"),nullptr);strbuf_free(bytes);
    Input* file=load_scene_asset("test/scene3d/assets/fidelity/drawables.gltf","text");ASSERT_NE(file,nullptr);
    const ModelMutation cases[]={{"\"mode\": 0","\"mode\": 2"},{"\"count\": 4","\"count\": 3"},{"\"TEXCOORD_0\": 2","\"TEXCOORD_2\": 2"}};
    invalid_mutations(file->root.get_string()->chars,cases);
}

TEST_F(ModelInputTest, GltfExportsDefaultUntexturedPointAndLineTopologies) {
    Input* owner=InputManager::create_input(nullptr);MarkBuilder b(owner);
    const double positions[]={0,0,0,1,0,0,1,1,0,0,0,0,1,1,0,0,1,0};
    Item geometry=b.element("geometry").attr("id","shared-geometry").attr("type","buffer")
        .attr("positions",model_numbers(b,positions,18)).final();
    Item material=b.element("material").attr("id","shared-material").attr("type","basic").attr("color","#ff0000").final();
    Item resources=b.element("resources").child(geometry).child(material).final();
    auto drawable=[&](const char* tag) {return b.element(tag).attr("geometry","shared-geometry").attr("material","shared-material").final();};
    Item scene=b.element("scene").child(resources).child(drawable("points")).child(drawable("line-segments"))
        .child(drawable("line")).child(drawable("points")).child(drawable("mesh")).final();
    for (bool binary : {false,true}) {
        SCOPED_TRACE(binary);StrBuf* out=strbuf_new();const char* error=nullptr;
        ASSERT_TRUE(format_gltf_bytes(scene,binary,out,&error))<<(error?error:"");
        Input* document=parse(out->str,binary?"glb-document":"json",binary?"drawables.glb":"drawables.json",out->length);
        Input* projected=parse(out->str,"scene3d-asset",binary?"drawables.glb":"drawables.gltf",out->length);
        strbuf_free(out);ASSERT_NE(document,nullptr);ASSERT_FALSE(document->parse_failed);
        ASSERT_NE(projected,nullptr);ASSERT_FALSE(projected->parse_failed)<<projected->parse_error_message;
        MapReader json=binary?ElementReader(document->root).get_attr("json").asMap():ItemReader(document->root.to_const()).asMap();
        auto meshes=json.get("meshes").asArray();ASSERT_EQ(meshes.length(),4);
        const int expected_modes[]={0,1,3};
        for (int i=0;i<3;i++) {
            auto primitive=meshes.get(i).asMap().get("primitives").asArray().get(0).asMap();
            EXPECT_EQ(primitive.get("mode").asInt(),expected_modes[i]);
            EXPECT_TRUE(primitive.get("attributes").asMap().get("NORMAL").isNull());
        }
        auto triangle=meshes.get(3).asMap().get("primitives").asArray().get(0).asMap();
        EXPECT_TRUE(triangle.get("mode").isNull());
        EXPECT_FALSE(triangle.get("attributes").asMap().get("NORMAL").isNull());
        for (const char* kind : {"points","line-segments","line"}) {
            lam::ArrayList<ElementReader> items;model_elements(ElementReader(projected->root),kind,&items);
            ASSERT_EQ(items.size(),!strcmp(kind,"points")?2u:1u);
            for (auto& item : items) {
                auto positions_out=item.findChildElement("geometry").get_attr("positions").asArray();
                ASSERT_EQ(positions_out.length(),18);EXPECT_DOUBLE_EQ(positions_out.get(3).asFloat(),1);
            }
        }
    }
    Item wide=b.element("points").attr("size",2.0).child(geometry).child(material).final();
    Item world=b.element("line").attr("size-mode","world").child(geometry).child(material).final();
    Item bad_mode=b.element("line").attr("size-mode",2).child(geometry).child(material).final();
    const double odd[]={0,1,2};
    Item odd_geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,18))
        .attr("indices",model_numbers(b,odd,3)).final();
    Item odd_line=b.element("line-segments").child(odd_geometry).child(material).final();
    const double uv[]={0,0,1,0,1,1,0,0,1,1,0,1};
    Item uv_geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,18))
        .attr("uvs",model_numbers(b,uv,12)).final();
    Item uv_points=b.element("points").child(uv_geometry).child(material).final();
    Item skinned_geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,18))
        .attr("skin-indices",model_numbers(b,odd,3)).final();
    Item skinned_points=b.element("points").child(skinned_geometry).child(material).final();
    const double sizes[]={1,1,1,1,1,2};
    Item sized_geometry=b.element("geometry").attr("type","buffer").attr("positions",model_numbers(b,positions,18))
        .attr("point-sizes",model_numbers(b,sizes,6)).final();
    Item sized_points=b.element("points").child(sized_geometry).child(material).final();
    for (Item bad : {wide,world,bad_mode,odd_line,uv_points,skinned_points,sized_points}) {
        StrBuf* out=strbuf_new();const char* error=nullptr;
        EXPECT_FALSE(format_gltf_bytes(b.element("scene").child(bad).final(),true,out,&error));
        EXPECT_NE(error,nullptr);strbuf_free(out);
    }
    // Invisible subtrees are omitted before their unsupported styling is inspected.
    Item hidden=b.element("points").attr("visible",false).attr("size",2.0).child(geometry).child(material).final();
    StrBuf* out=strbuf_new();const char* error=nullptr;
    EXPECT_TRUE(format_gltf_bytes(b.element("scene").child(hidden).final(),true,out,&error))<<(error?error:"");
    strbuf_free(out);
}

TEST_F(ModelInputTest, MToonProjectsShadingAndTakesPrecedenceOverUnlitFallback) {
    const char* source = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
        "buffers":[{"byteLength":60,"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"}],
        "bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},{"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"}],
        "images":[{"uri":"data:image/png;base64,AAAA"}],"textures":[{"source":0}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"material":0}]}],
        "extensionsUsed":["KHR_materials_unlit","VRMC_materials_mtoon"],"materials":[{"alphaMode":"BLEND","extensions":{
        "KHR_materials_unlit":{},"VRMC_materials_mtoon":{"specVersion":"1.0","shadeColorFactor":[1,0,0],
        "shadingShiftFactor":0.2,"shadingToonyFactor":0.7,"giEqualizationFactor":0.6,"shadeMultiplyTexture":{"index":0},
        "shadingShiftTexture":{"index":0,"scale":0.5},"parametricRimColorFactor":[0,1,0],
        "rimLightingMixFactor":0.3,"parametricRimFresnelPowerFactor":2,"parametricRimLiftFactor":0.1,
        "rimMultiplyTexture":{"index":0},"matcapFactor":[1,0,1],"matcapTexture":{"index":0},
        "outlineWidthMode":"worldCoordinates","outlineWidthFactor":0.2,"outlineWidthMultiplyTexture":{"index":0},
        "outlineColorFactor":[1,0,0],"outlineLightingMixFactor":0.5,
        "uvAnimationMaskTexture":{"index":0},"uvAnimationScrollXSpeedFactor":0.2,
        "uvAnimationScrollYSpeedFactor":-0.3,"uvAnimationRotationSpeedFactor":0.4,
        "transparentWithZWrite":true,"renderQueueOffsetNumber":3}}}]})";
    Input* input=parse(source,"scene3d-asset","mtoon.gltf");ASSERT_NE(input,nullptr);ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    lam::ArrayList<ElementReader> materials;model_elements(ElementReader(input->root),"material",&materials);
    ASSERT_GE(materials.size(),1u);ElementReader material=materials[0];
    EXPECT_STREQ(material.get_attr("type").cstring(),"standard");EXPECT_TRUE(material.get_attr("mtoon").asBool());
    EXPECT_STREQ(material.get_attr("mtoon-shade").cstring(),"#ff0000");
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-shift").asFloat(),.2);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-toony").asFloat(),.7);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-gi-equalization").asFloat(),.6);
    EXPECT_FALSE(material.get_attr("mtoon-shade-texture").isNull());
    EXPECT_FALSE(material.get_attr("mtoon-shift-texture").isNull());
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-shift-scale").asFloat(),.5);
    EXPECT_STREQ(material.get_attr("mtoon-rim").cstring(),"#00ff00");
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-rim-mix").asFloat(),.3);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-rim-power").asFloat(),2);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-rim-lift").asFloat(),.1);
    EXPECT_FALSE(material.get_attr("mtoon-rim-texture").isNull());
    EXPECT_STREQ(material.get_attr("mtoon-matcap").cstring(),"#ff00ff");
    EXPECT_FALSE(material.get_attr("mtoon-matcap-texture").isNull());
    EXPECT_STREQ(material.get_attr("mtoon-outline-mode").cstring(),"world");
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-outline-width").asFloat(),.2);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-outline-mix").asFloat(),.5);
    EXPECT_STREQ(material.get_attr("mtoon-outline").cstring(),"#ff0000");
    EXPECT_FALSE(material.get_attr("mtoon-outline-texture").isNull());
    EXPECT_FALSE(material.get_attr("mtoon-uv-mask-texture").isNull());
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-uv-scroll-x").asFloat(),.2);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-uv-scroll-y").asFloat(),-.3);
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-uv-rotation").asFloat(),.4);
    EXPECT_TRUE(material.get_attr("mtoon-zwrite").asBool());
    EXPECT_DOUBLE_EQ(material.get_attr("mtoon-queue").asFloat(),3);
    StrBuf* output=strbuf_new();const char* error=nullptr;
    EXPECT_FALSE(format_gltf_bytes(input->root,true,output,&error));ASSERT_NE(error,nullptr);
    EXPECT_NE(strstr(error,"MToon"),nullptr);strbuf_free(output);
    const ModelMutation cases[]={{"\"specVersion\":\"1.0\"","\"specVersion\":\"2.0\""},
        {"\"shadingToonyFactor\":0.7","\"shadingToonyFactor\":1.1"},
        {"\"giEqualizationFactor\":0.6","\"giEqualizationFactor\":1.1"},
        {"\"shadeColorFactor\":[1,0,0]","\"shadeColorFactor\":[1,0]"},
        {"\"rimLightingMixFactor\":0.3","\"rimLightingMixFactor\":1.3"},
        {"\"parametricRimFresnelPowerFactor\":2","\"parametricRimFresnelPowerFactor\":-1"},
        {"\"outlineWidthMode\":\"worldCoordinates\"","\"outlineWidthMode\":\"other\""},
        {"\"outlineWidthMode\":\"worldCoordinates\"","\"outlineWidthMode\":1"},
        {"\"outlineWidthFactor\":0.2","\"outlineWidthFactor\":-1"},
        {"\"outlineLightingMixFactor\":0.5","\"outlineLightingMixFactor\":2"},
        {"\"uvAnimationScrollXSpeedFactor\":0.2","\"uvAnimationScrollXSpeedFactor\":\"bad\""},
        {"\"renderQueueOffsetNumber\":3","\"renderQueueOffsetNumber\":-1"},
        {"\"transparentWithZWrite\":true","\"transparentWithZWrite\":\"true\""},
        {"\"alphaMode\":\"BLEND\"","\"alphaMode\":\"OPAQUE\""}};
    invalid_mutations(source,cases);
}

TEST_F(ModelInputTest, MToonMatcapDoesNotRequireMeshUvCoordinates) {
    const char* source = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
        "buffers":[{"byteLength":36,"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
        "bufferViews":[{"buffer":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}],
        "images":[{"uri":"data:image/png;base64,AAAA"}],"textures":[{"source":0}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0}]}],
        "extensionsUsed":["VRMC_materials_mtoon"],"materials":[{"extensions":{"VRMC_materials_mtoon":
        {"specVersion":"1.0","matcapTexture":{"index":0,"texCoord":1}}}}]})";
    Input* input=parse(source,"scene3d-asset","matcap.gltf");ASSERT_NE(input,nullptr);
    ASSERT_FALSE(input->parse_failed)<<input->parse_error_message;
    lam::ArrayList<ElementReader> materials;model_elements(ElementReader(input->root),"material",&materials);
    ASSERT_GE(materials.size(),1u);EXPECT_FALSE(materials[0].get_attr("mtoon-matcap-texture").isNull());
    EXPECT_STREQ(materials[0].get_attr("mtoon-matcap").cstring(),"#ffffff");
}

TEST_F(ModelInputTest, UsdStaticTypedLayerAndArchiveOwnTheirSource) {
    const char* source="#usda 1.0\n(defaultPrim = \"Root\")\ndef Xform \"Root\" {\n"
        "custom uint64 inventory:id = 18446744073709551615\n"
        "custom point3f[] inspection:marks = []\n"
        "float2[] primvars:st = [(0,1)] (interpolation = \"vertex\")\n"
        "custom token label = \"\"\n"
        "custom int64 low = -9223372036854775808\n}\n";
    Input* layer=parse(source,"usda");
    ASSERT_NE(layer,nullptr);
    ASSERT_FALSE(layer->parse_failed)<<layer->parse_error_message;
    auto obj=ElementReader(layer->root).findChildElement("spec");
    ASSERT_EQ(obj.childCount(),5);
    EXPECT_EQ(obj.childAt(0).asElement().get_attr("value").asUInt64(),UINT64_MAX);
    EXPECT_STREQ(obj.childAt(1).asElement().get_attr("dtype").cstring(),"point3f[]");
    EXPECT_TRUE(obj.childAt(1).asElement().get_attr("value").isArray());
    EXPECT_STREQ(obj.childAt(2).asElement().findChildElement("meta").get_attr("value").cstring(),"vertex");
    EXPECT_STREQ(obj.childAt(3).asElement().get_attr("value").cstring(),"");
    EXPECT_EQ(obj.childAt(4).asElement().get_attr("value").asInt(),INT64_MIN);
    StrBuf* bytes=strbuf_new();
    const char* reason=nullptr;
    ASSERT_TRUE(format_usd(layer->root,true,bytes,&reason))<<reason;
    Input* zip=parse(bytes->str,"usdz","model.usdz",bytes->length);
    strbuf_free(bytes);
    ASSERT_NE(zip,nullptr);
    ASSERT_FALSE(zip->parse_failed)<<zip->parse_error_message;
    auto package=ElementReader(zip->root);
    EXPECT_STREQ(package.get_attr("root").cstring(),"model.usda");
    EXPECT_STREQ(package.findChildElement("usdLayer").get_attr("source").cstring(),source);
}

TEST_F(ModelInputTest, UsdRelocationsDictionariesAndUnboundedLimits) {
    Input* layer=parse("#usda 1.0\n(relocates = {</A/B>: </A/C>})\n"
        "def Xform \"A\" (customData = { dictionary nested = { int code = 3 } }) {\n"
        "float lower = -inf\nfloat upper = inf\n}\n","usda");
    ASSERT_NE(layer,nullptr);
    ASSERT_FALSE(layer->parse_failed)<<layer->parse_error_message;
    auto root=ElementReader(layer->root);
    auto pair=root.findChildElement("meta").get_attr("value").asArray().get(0).asElement();
    EXPECT_STREQ(pair.get_attr("to").cstring(),"/A/C");
    auto obj=root.findChildElement("spec");
    auto nested=obj.childAt(0).asElement().get_attr("value").asElement();
    EXPECT_STREQ(nested.childAt(0).asElement().get_attr("key").cstring(),"nested");
    EXPECT_LT(obj.childAt(1).asElement().get_attr("value").asFloat(),-1e38);
    EXPECT_GT(obj.childAt(2).asElement().get_attr("value").asFloat(),1e38);
    Input* bad=parse("#usda 1.0\n(relocates = {</A/B> </A/C>})\n","usda");
    ASSERT_NE(bad,nullptr);
    EXPECT_TRUE(bad->parse_failed);
}

TEST_F(ModelInputTest, UsdRejectsTruncationAndOutOfRangeNumbers) {
    for (const char* bad : {"point3f[] points = [(0,0)]","int x = 2147483648","uint x = -1",
            "float x = \"2\"","float x = \"inf\"","float[] x = [None]","uint64 x = 18446744073709551616",
            "string x = \"oops","float[] x = [1,2"}) {
        SCOPED_TRACE(bad);
        StrBuf* s=strbuf_new();
        strbuf_append_format(s,"#usda 1.0\ndef Xform \"Root\" {\n%s\n}\n",bad);
        Input* input=parse(s->str,"usda");
        strbuf_free(s);
        ASSERT_NE(input,nullptr);
        EXPECT_TRUE(input->parse_failed);
    }
}
