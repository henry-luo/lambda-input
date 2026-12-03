#include <gtest/gtest.h>
#include "test_input_test_helpers.hpp"
#include "lambda/input/input.hpp"
#include "lambda/core/mark_reader.hpp"
#include "lib/str.h"
#include <stdlib.h>
#include <string.h>

class NativeMathInputTest : public ::testing::Test {
protected:
    Input* parse(const char* source, const char* flavor) {
        String* type = create_lambda_string("math");
        String* name = create_lambda_string(flavor);
        Input* input = input_from_source_n(source, strlen(source), nullptr, type, name);
        free(type);
        free(name);
        return input;
    }
    void TearDown() override { InputManager::destroy_global(); }
};

TEST_F(NativeMathInputTest, TexDocumentsRequireRuntimeOrDeferTheirSource) {
    const char* source = "\\begin{document}Hello\\end{document}";
    const char* formats[] = {"tex", "latex", "latex-ts"};
    for (const char* format : formats) {
        String* type = create_lambda_string(format);
        Input* direct = input_from_source_n(source, strlen(source), nullptr, type, nullptr);
        ASSERT_NE(direct, nullptr);
        EXPECT_TRUE(direct->parse_failed);
        EXPECT_EQ(get_type_id(direct->root), LMD_TYPE_ERROR);
        const char* deferred = nullptr;
        Input* captured = input_from_source_n_with_deferred_tex(source, strlen(source), nullptr,
            type, nullptr, nullptr, nullptr, &deferred);
        ASSERT_NE(captured, nullptr);
        ASSERT_FALSE(captured->parse_failed);
        ASSERT_NE(deferred, nullptr);
        EXPECT_STREQ(deferred, !strcmp(format, "tex") ? "tex" : "latex");
        EXPECT_EQ(get_type_id(captured->root), LMD_TYPE_STRING);
        free(type);
    }
}

// the native compatibility corpus exercises the resulting AST through Script.
TEST_F(NativeMathInputTest, AsciiAliasesRequireRuntimeOrDeferTheirSource) {
    struct Format { const char* type; const char* flavor; };
    const Format formats[] = {{"math", "ascii"}, {"math", "asciimath"},
        {"math-ascii", nullptr}, {"math-asciimath", nullptr}};
    const char source[] = {'a', '+', 'b', '+', 'c'};
    for (const Format& format : formats) {
        SCOPED_TRACE(format.type);
        String* type = create_lambda_string(format.type);
        String* flavor = format.flavor ? create_lambda_string(format.flavor) : nullptr;
        Input* direct = input_from_source_n(source, 3, nullptr, type, flavor);
        ASSERT_NE(direct, nullptr);
        EXPECT_TRUE(direct->parse_failed);
        EXPECT_EQ(get_type_id(direct->root), LMD_TYPE_ERROR);
        EXPECT_STREQ(direct->parse_error_message, "AsciiMath requires a Lambda runtime host");

        const char* deferred = nullptr;
        Input* captured = input_from_source_n_with_deferred_tex(source, 3, nullptr,
            type, flavor, nullptr, nullptr, &deferred);
        ASSERT_NE(captured, nullptr);
        ASSERT_FALSE(captured->parse_failed);
        ASSERT_NE(deferred, nullptr);
        EXPECT_STREQ(deferred, "math-ascii");
        ASSERT_EQ(get_type_id(captured->root), LMD_TYPE_STRING);
        EXPECT_EQ(captured->root.get_len(), 3u);
        EXPECT_EQ(memcmp(captured->root.get_chars(), "a+b", 3), 0);
        free(type);
        free(flavor);
    }
}

// The fraction AST itself is checked through the runtime in test_math_script_public.
TEST_F(NativeMathInputTest, LatexMathRequiresRuntimeOrDefersItsSource) {
    Input* input = parse("\\frac{a}{b}", "latex");
    ASSERT_NE(input, nullptr);
    EXPECT_TRUE(input->parse_failed);
    String* type = create_lambda_string("math");
    String* flavor = create_lambda_string("latex");
    const char* deferred = nullptr;
    const char* source = "\\frac{a}{b}";
    Input* captured = input_from_source_n_with_deferred_tex(source, strlen(source), nullptr,
        type, flavor, nullptr, nullptr, &deferred);
    ASSERT_NE(captured, nullptr);
    EXPECT_FALSE(captured->parse_failed);
    ASSERT_NE(deferred, nullptr);
    EXPECT_STREQ(deferred, "math");
    EXPECT_EQ(get_type_id(captured->root), LMD_TYPE_STRING);
    free(type);
    free(flavor);
}

TEST_F(NativeMathInputTest, MarkdownRetainsTexMathForRuntimeParsing) {
    const char* source = "Before $x^2$ after.";
    String* type = create_lambda_string("markdown");
    InputParseOptions options = {};
    options.embedded_math = true;
    Input* input = input_from_source_with_options(source, nullptr, type, nullptr, &options);
    free(type);
    ASSERT_NE(input, nullptr);
    ASSERT_FALSE(input->parse_failed);
    ASSERT_NE(input->embedded_math, nullptr);
    ASSERT_EQ(input->embedded_math->length, 1);
    Element* node = input->embedded_math->items[0].element;
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->get_attr("ast").type_id(), LMD_TYPE_NULL);
    ASSERT_EQ(node->length, 1);
    EXPECT_STREQ(node->items[0].get_chars(), "x^2");
}

TEST_F(NativeMathInputTest, MarkdownRetainsAsciiMathForRuntimeParsing) {
    const char* sources[] = {
        "```asciimath\nalpha_1 + 2\n```\n",
        "```ascii-math\nalpha_1 + 2\n```\n"
    };
    for (const char* source : sources) {
        String* type = create_lambda_string("markdown");
        InputParseOptions options = {};
        options.embedded_math = true;
        Input* input = input_from_source_with_options(source, nullptr, type, nullptr, &options);
        free(type);
        ASSERT_NE(input, nullptr);
        ASSERT_FALSE(input->parse_failed);
        ASSERT_NE(input->embedded_math, nullptr);
        ASSERT_EQ(input->embedded_math->length, 1);
        ElementReader node(input->embedded_math->items[0]);
        EXPECT_STREQ(node.get_attr_string("flavor"), "ascii");
        EXPECT_EQ(node.get_attr("ast").item().type_id(), LMD_TYPE_NULL);
        ASSERT_EQ(node.childCount(), 1);
        EXPECT_STREQ(node.childAt(0).cstring(), "alpha_1 + 2");
    }
}
