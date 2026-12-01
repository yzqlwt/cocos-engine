/****************************************************************************
 Copyright (c) 2021-2023 Xiamen Yaji Software Co., Ltd.

 http://www.cocos.com

 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights to
 use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 of the Software, and to permit persons to whom the Software is furnished to do so,
 subject to the following conditions:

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
#include "ProgramUtils.h"

namespace cc {

namespace render {

namespace {

int32_t getBitCount(int64_t cnt) {
    return std::ceil(std::log2(std::max<int64_t>(cnt, 2)));
}

ccstd::string mapDefine(const IDefineInfo &info, const ccstd::optional<MacroRecord::mapped_type> &def);

template <class ShaderInfoT>
ccstd::unordered_map<ccstd::string, uint32_t> genHandlesImpl(const ShaderInfoT &tmpl) {
    ccstd::unordered_map<ccstd::string, uint32_t> handleMap{};
    // block member handles
    for (const auto &block : tmpl.blocks) {
        const auto members = block.members;
        uint32_t offset = 0;
        for (const auto &uniform : members) {
            handleMap[uniform.name] = genHandle(block.binding,
                                                uniform.type,
                                                uniform.count,
                                                offset);
            offset += (getTypeSize(uniform.type) >> 2) * uniform.count; // assumes no implicit padding, which is guaranteed by effect compiler
        }
    }
    // samplerTexture handles
    for (const auto &samplerTexture : tmpl.samplerTextures) {
        handleMap[samplerTexture.name] = genHandle(samplerTexture.binding,
                                                   samplerTexture.type,
                                                   samplerTexture.count);
    }
    return handleMap;
}

} // namespace

void populateMacros(IProgramInfo &tmpl) {
    // calculate option mask offset
    int32_t offset = 0;
    for (auto &def : tmpl.defines) {
        int32_t cnt = 1;
        if (def.type == "number") {
            const auto &range = def.range.value();
            const int64_t min = range[0];
            const int64_t max = range[1];
            cnt = getBitCount(max - min + 1);
            def.map = [min, max](const MacroValue &value) -> int64_t {
                int64_t number;
                if (const auto *integer = ccstd::get_if<int32_t>(&value)) {
                    number = *integer;
                } else if (const auto *boolean = ccstd::get_if<bool>(&value)) {
                    number = *boolean;
                } else {
                    return -1;
                }
                return number >= min && number <= max ? number - min : -1;
            };
        } else if (def.type == "string") {
            cnt = getBitCount(static_cast<int32_t>(def.options.value().size()));
            def.map = [options = def.options.value()](const MacroValue &value) -> int64_t {
                if (const auto *text = ccstd::get_if<ccstd::string>(&value)) {
                    const auto iter = std::find(options.begin(), options.end(), *text);
                    if (iter != options.end()) {
                        return iter - options.begin();
                    }
                }
                return -1;
            };
        } else if (def.type == "boolean") {
            def.map = [](const MacroValue &value) -> int32_t {
                return macroRecordAsBool(value) ? 1 : 0;
            };
        }
        def.offset = offset;
        offset += cnt;
    }
    if (offset > 31) {
        tmpl.uber = true;
    }
    // generate constant macros
    {
        tmpl.constantMacros.clear();
        std::stringstream ss;
        for (auto &key : tmpl.builtins.statistics) {
            ss << "#define " << key.first << " " << key.second << std::endl;
        }
        tmpl.constantMacros = ss.str();
    }
}

ccstd::unordered_map<ccstd::string, uint32_t> genHandles(const IProgramInfo &tmpl) {
    return genHandlesImpl(tmpl);
}

ccstd::unordered_map<ccstd::string, uint32_t> genHandles(const gfx::ShaderInfo &tmpl) {
    return genHandlesImpl(tmpl);
}

ccstd::string getVariantKey(const IProgramInfo &tmpl, const MacroRecord &defines) {
    const auto &tmplDefs = tmpl.defines;
    if (!tmpl.uber) {
        uint32_t key = 0;
        bool fits = true;
        for (const auto &tmplDef : tmplDefs) {
            auto itDef = defines.find(tmplDef.name);
            if (itDef == defines.end() || !tmplDef.map) {
                continue;
            }
            const auto mapped = tmplDef.map(itDef->second);
            if (mapped < 0) {
                fits = false;
                break;
            }
            key |= static_cast<uint32_t>(mapped) << tmplDef.offset;
        }
        if (fits) {
            std::stringstream packed;
            packed << std::hex << key << '|' << std::to_string(tmpl.hash);
            return packed.str();
        }
    }

    std::stringstream key;
    key << "u|";
    for (const auto &tmplDef : tmplDefs) {
        const auto itDef = defines.find(tmplDef.name);
        if (itDef == defines.end() || !tmplDef.map) {
            continue;
        }
        const auto &value = itDef->second;
        const auto mapped = tmplDef.map(value);
        if (mapped > 0) {
            key << tmplDef.offset << ':' << mapped << '|';
        } else if (mapped < 0) {
            const auto text = mapDefine(tmplDef, value);
            key << tmplDef.offset << ':' << text.size() << '=' << text << macroRecordAsBool(value) << '|';
        }
    }
    key << std::to_string(tmpl.hash);
    return key.str();
}

namespace {

ccstd::string mapDefine(const IDefineInfo &info, const ccstd::optional<MacroRecord::mapped_type> &def) {
    if (info.type == "boolean") {
        return def.has_value() ? (macroRecordAsBool(def.value()) ? "1" : "0") : "0";
    }
    if (info.type == "string") {
        return def.has_value() ? macroRecordAsString(def.value()) : info.options.value()[0];
    }
    if (info.type == "number") {
        return def.has_value() ? macroRecordAsString(def.value()) : std::to_string(info.range.value()[0]);
    }
    CC_LOG_WARNING("unknown define type '%s', name: %s", info.type.c_str(), info.name.c_str());
    return "-1"; // should neven happen
}

bool dependencyCheck(const IProgramInfo &tmpl, const ccstd::vector<ccstd::string> &dependencies, const MacroRecord &defines) {
    for (const auto &d : dependencies) { // NOLINT(readability-use-anyofallof)
        const bool negated = d[0] == '!';
        const auto name = negated ? d.substr(1) : d;
        const auto it = defines.find(name);
        bool enabled = false;
        if (it != defines.end()) {
            enabled = macroRecordAsBool(it->second);
        } else {
            const auto def = std::find_if(tmpl.defines.begin(), tmpl.defines.end(), [&name](const auto &entry) {
                return entry.name == name;
            });
            if (def != tmpl.defines.end()) {
                if (def->type == "number") {
                    enabled = def->range.value()[0] != 0;
                } else if (def->type == "string") {
                    enabled = def->options.value()[0] == "true";
                }
            }
        }
        if (enabled == negated) {
            return false;
        }
    }
    return true;
}

template <class Vector>
ccstd::vector<gfx::Attribute> getActiveAttributesImpl(
    const IProgramInfo &tmpl,
    const Vector &gfxAttributes, const MacroRecord &defines) {
    ccstd::vector<gfx::Attribute> out{};
    const auto &attributes = tmpl.attributes;
    for (auto i = 0; i < attributes.size(); i++) {
        if (!dependencyCheck(tmpl, attributes[i].defines, defines)) {
            continue;
        }
        out.emplace_back(gfxAttributes[i]);
    }
    return out;
}

} // namespace

ccstd::vector<IMacroInfo> prepareDefines(const MacroRecord &records, const ccstd::vector<IDefineRecord> &defList) {
    ccstd::vector<IMacroInfo> macros{};
    for (const auto &tmp : defList) {
        const auto &name = tmp.name;
        auto it = records.find(name);
        auto value = mapDefine(tmp, it == records.end() ? ccstd::nullopt : ccstd::optional<MacroValue>(it->second));
        const bool isDefault = it == records.end() || value == mapDefine(tmp, ccstd::nullopt);
        macros.emplace_back();
        auto &info = macros.back();
        info.name = name;
        info.value = value;
        info.isDefault = isDefault;
    }
    return macros;
}

ccstd::vector<gfx::Attribute> getActiveAttributes(
    const IProgramInfo &tmpl,
    const ccstd::vector<gfx::Attribute> &gfxAttributes, const MacroRecord &defines) {
    return getActiveAttributesImpl(tmpl, gfxAttributes, defines);
}

ccstd::vector<gfx::Attribute> getActiveAttributes(
    const IProgramInfo &tmpl,
    const ccstd::pmr::vector<gfx::Attribute> &gfxAttributes, const MacroRecord &defines) {
    return getActiveAttributesImpl(tmpl, gfxAttributes, defines);
}

ccstd::string getShaderInstanceName(const ccstd::string &name, const ccstd::vector<IMacroInfo> &macros) {
    std::stringstream ret;
    ret << name;
    for (const auto &cur : macros) {
        if (!cur.isDefault) {
            ret << "|" << cur.name << cur.value;
        }
    }
    return ret.str();
}

void addEffectDefaultProperties(EffectAsset &effect) {
    for (auto &tech : effect._techniques) {
        for (auto &pass : tech.passes) {
            // grab default property declaration if there is none
            if (pass.propertyIndex.has_value() && !pass.properties.has_value()) {
                pass.properties = tech.passes[pass.propertyIndex.value()].properties;
            }
        }
    }
}

} // namespace render

} // namespace cc
