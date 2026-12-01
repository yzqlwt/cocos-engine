/****************************************************************************
Copyright (c) 2022 Xiamen Yaji Software Co., Ltd.

http://www.cocos2d-x.org

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
****************************************************************************/

#include <boost/container/pmr/global_resource.hpp>
#include "cocos/renderer/core/ProgramUtils.h"
#include "cocos/renderer/pipeline/custom/NativePipelineTypes.h"
#include "cocos/renderer/pipeline/custom/RenderingModule.h"
#include "gtest/gtest.h"

TEST(NativeProgramLibraryTest, PreparesAttributesAndDeduplicatesWithoutCreatingShaders) {
    using namespace cc;
    using namespace cc::render;

    auto *resource = boost::container::pmr::get_default_resource();
    NativeProgramLibrary library{resource};
    auto &phase = library.phases.emplace(0U, ProgramGroup{resource}).first->second;
    ProgramInfo info{resource};
    info.programInfo.hash = 1;
    auto &define = info.programInfo.defines.emplace_back();
    define.name = "CC_INSTANCED_TEST";
    define.type = "boolean";
    populateMacros(info.programInfo);

    auto &attribute = info.programInfo.attributes.emplace_back();
    attribute.name = "a_test";
    attribute.defines = {"CC_INSTANCED_TEST"};
    info.attributes.emplace_back(gfx::Attribute{"a_test", gfx::Format::RGBA32F, false, 0, true, 0});
    auto &defaultAttribute = info.programInfo.attributes.emplace_back();
    defaultAttribute.name = "a_default";
    defaultAttribute.defines = {"!CC_INSTANCED_TEST"};
    info.attributes.emplace_back(gfx::Attribute{"a_default", gfx::Format::RGBA32F, false, 0, false, 1});
    phase.programInfos.emplace("test", std::move(info));

    auto *base = prepareProgramVariant(library, 0, "test", {});
    auto *explicitDefault = prepareProgramVariant(library, 0, "test", {{"CC_INSTANCED_TEST", false}});
    auto *instanced = prepareProgramVariant(library, 0, "test", {{"CC_INSTANCED_TEST", true}});

    ASSERT_NE(base, nullptr);
    ASSERT_NE(instanced, nullptr);
    EXPECT_EQ(base, explicitDefault);
    EXPECT_NE(base, instanced);
    EXPECT_EQ(phase.programProxies.size(), 2U);
    const auto &baseAttributes = getProgramVariantAttributes(*explicitDefault);
    ASSERT_EQ(baseAttributes.size(), 1U);
    EXPECT_EQ(baseAttributes[0].name, "a_default");
    const auto &attributes = getProgramVariantAttributes(*instanced);
    ASSERT_EQ(attributes.size(), 1U);
    EXPECT_EQ(attributes[0].name, "a_test");
    EXPECT_TRUE(attributes[0].isInstanced);
    EXPECT_EQ(base->getShader(), nullptr);
    EXPECT_EQ(instanced->getShader(), nullptr);
}

TEST(NativeProgramLibraryTest, KeysMatchShaderMacrosInPackedAndWidePrograms) {
    using namespace cc;
    using namespace cc::render;

    IProgramInfo info;
    info.hash = 1;
    auto &flag = info.defines.emplace_back();
    flag.name = "FLAG";
    flag.type = "boolean";
    auto &number = info.defines.emplace_back();
    number.name = "NUMBER";
    number.type = "number";
    number.range = {{0, 1}};
    auto &later = info.defines.emplace_back();
    later.name = "LATER";
    later.type = "boolean";
    populateMacros(info);
    ASSERT_FALSE(info.uber);

    const auto disabled = getVariantKey(info, {{"FLAG", false}});
    const auto enabled = getVariantKey(info, {{"FLAG", true}});
    EXPECT_NE(disabled, enabled);
    for (const ccstd::string text : {"0", "", "false"}) {
        EXPECT_EQ(getVariantKey(info, {{"FLAG", text}}), disabled);
    }
    EXPECT_EQ(getVariantKey(info, {{"FLAG", ccstd::string{"true"}}}), enabled);
    EXPECT_NE(getVariantKey(info, {{"NUMBER", 2}}), getVariantKey(info, {{"LATER", true}}));

    info.defines[1].range = {{0, 1023}};
    auto &tail = info.defines.emplace_back();
    tail.name = "TAIL";
    tail.type = "number";
    tail.range = {{0, 1048575}};
    populateMacros(info);
    ASSERT_TRUE(info.uber);
    EXPECT_NE(getVariantKey(info, {{"NUMBER", 10}}), getVariantKey(info, {{"LATER", false}}));
    EXPECT_NE(getVariantKey(info, {{"NUMBER", 11}}), getVariantKey(info, {{"LATER", true}}));
    EXPECT_EQ(getVariantKey(info, {}), getVariantKey(info, {{"NUMBER", 0}, {"LATER", false}}));
}
