// MobileGlues - gl/shader.cpp
// Copyright (c) 2025-2026 MobileGL-Dev
// Licensed under the GNU Lesser General Public License v2.1:
//   https://www.gnu.org/licenses/old-licenses/lgpl-2.1.txt
// SPDX-License-Identifier: LGPL-2.1-only
// End of Source File Header

#include <cctype>
#include <regex>
#include "shader.h"

#include <GL/gl.h>
#include "log.h"
#include "program.h"
#include "../gles/loader.h"
#include "../includes.h"
#include "glsl/glsl_for_es.h"
#include "../config/settings.h"
#include "FSR1/FSR1.h"

#define DEBUG 0

struct shader_t shaderInfo;

UnorderedMap<GLuint, bool> shader_map_is_sampler_buffer_emulated;

// The uniform initialisers stripped from each translated shader, applied by
// glLinkProgram once a program using the shader links. A shader without any has
// no entry.
UnorderedMap<GLuint, std::vector<uniform_default_t>> shader_uniform_defaults;

bool can_run_essl3(unsigned int esversion, const char* glsl) {
    if (strncmp(glsl, "#version 100", 12) == 0) {
        return true;
    }

    unsigned int glsl_version = 0;
    if (strncmp(glsl, "#version 300 es", 15) == 0) {
        glsl_version = 300;
    } else if (strncmp(glsl, "#version 310 es", 15) == 0) {
        glsl_version = 310;
    } else if (strncmp(glsl, "#version 320 es", 15) == 0) {
        glsl_version = 320;
    } else {
        return false;
    }
    return esversion >= glsl_version;
}

bool is_direct_shader(const char* glsl) {
    bool es3_ability = can_run_essl3(hardware->es_version, glsl);
    return es3_ability;
}

bool check_if_sampler_buffer_used(std::string str) {
    return str.find("samplerBuffer") != std::string::npos;
}

// Minecraft 26.3 (RenderPearl) declares its order-independent-transparency
// attachments as an output array and writes it with a loop variable:
//
//   layout(location = 0) out vec4 coeff[OIT_COEFF_ATTACHMENT_COUNT];
//   for (int attachmentIndex = 0; ... ) coeff[attachmentIndex][i] = ...;
//
// Desktop GLSL accepts that, but GLES 3.2 does not allow a non-constant index
// into an output array, and SPIRV-Cross carries the dynamic index into its ESSL
// output. Replace the array with scalar outputs and unroll the writes before
// translation. The per-attachment guards are preprocessor conditions, so this
// works without knowing the value of OIT_COEFF_ATTACHMENT_COUNT here.
static std::string fix_renderpearl_oit_outputs(std::string src) {
    // The final-ESSL pass below is the one that sees MC 26.3's shaders: they are
    // already translated by the game (shaderc/SPIRV-Cross) and handed to us as
    // ESSL. Leaving this source-level pass inert avoids rewriting a declaration
    // whose write loop we cannot match (different temporary names).
    return src;
}
#if 0
static std::string fix_renderpearl_oit_outputs_old(std::string src) {
    if (src.find("coeff[attachmentIndex]") == std::string::npos) return src;

    static const std::regex decl(R"(layout\s*\(\s*location\s*=\s*0\s*\)\s*out\s+(?:highp\s+)?vec4\s+coeff\s*\[[^]]*\]\s*;)");
    if (!std::regex_search(src, decl)) return src;

    std::string outputs;
    for (int a = 0; a < 8; ++a) {
        outputs += "layout(location = " + std::to_string(a) + ") out highp vec4 mgOitCoeff" +
                   std::to_string(a) + ";\n";
    }
    src = std::regex_replace(src, decl, outputs);

    std::string writes;
    for (int a = 0; a < 8; ++a) {
        writes += "#if OIT_COEFF_ATTACHMENT_COUNT > " + std::to_string(a) + "\n";
        writes += "    mgOitCoeff" + std::to_string(a) + " = vec4(";
        for (int i = 0; i < 4; ++i) {
            if (i) writes += ", ";
            writes += "coefficients[" + std::to_string(a * 4 + i) + "]";
        }
        writes += ");\n#endif\n";
    }
    static const std::regex wholeLoop(
        R"(for\s*\(\s*int\s+attachmentIndex\s*=\s*0\s*;\s*attachmentIndex\s*<\s*OIT_COEFF_ATTACHMENT_COUNT\s*;\s*attachmentIndex\s*\+\+\s*\)\s*\{\s*for\s*\(\s*int\s+i\s*=\s*0\s*;\s*i\s*<\s*4\s*;\s*i\s*\+\+\s*\)\s*\{\s*coeff\s*\[\s*attachmentIndex\s*\]\s*\[\s*i\s*\]\s*=\s*coefficients\s*\[\s*attachmentIndex\s*\*\s*4\s*\+\s*i\s*\]\s*;\s*\}\s*\})");
    if (!std::regex_search(src, wholeLoop)) return src;
    src = std::regex_replace(src, wholeLoop, writes);

    LOG_W_FORCE("RenderPearl OIT output array rewritten into scalar outputs")
    return src;
}
#endif

// Same problem, applied to the final ESSL that actually goes to the driver.
// MC 26.3 can translate its own shaders (shaderc/SPIRV-Cross via LWJGL) and hand
// MobileGlues ESSL directly, so the source-level rewrite above never sees it.
// At this point the OIT macros are already resolved to numbers.
static std::string fix_renderpearl_oit_essl(std::string src) {
    if (src.find("[attachmentIndex]") == std::string::npos &&
        src.find("[ attachmentIndex ]") == std::string::npos)
        return src;

    // SPIRV-Cross renames the MC output array (`coeff`) to something like
    // `fragData` / `_out_var...`, so match *any* vec4 output array at location 0.
    static const std::regex decl(
        R"(layout\s*\(\s*location\s*=\s*0\s*\)\s*out\s+(?:(?:highp|mediump|lowp)\s+)?vec4\s+([A-Za-z_][A-Za-z_0-9]*)\s*\[\s*(\d+)\s*\]\s*;)");
    std::smatch m;
    if (!std::regex_search(src, m, decl)) return src;
    const std::string oldName = m[1].str();
    int count = std::stoi(m[2].str());
    if (count <= 0 || count > 8) count = 8;

    std::string outputs;
    for (int a = 0; a < count; ++a) {
        outputs += "layout(location = " + std::to_string(a) + ") out highp vec4 mgOitCoeff" +
                   std::to_string(a) + ";\n";
    }
    // Fully unroll both indices: GLES is strict about non-constant component
    // indices on outputs, so never index the vec4 with a runtime value.
    outputs += "void mgOitWrite(int idx, int i, float v) {\n";
    bool first = true;
    for (int a = 0; a < count; ++a) {
        for (int c = 0; c < 4; ++c) {
            outputs += (first ? "    " : "    else ") + std::string("if (idx == ") + std::to_string(a) +
                       " && i == " + std::to_string(c) + ") mgOitCoeff" + std::to_string(a) + "[" +
                       std::to_string(c) + "] = v;\n";
            first = false;
        }
    }
    outputs += "}\n";
    src = std::regex_replace(src, decl, outputs);

    // Any element write through the loop variable is redirected to the helper.
    // The inner loop counter is compiler-generated (`i_1`, `i_2`, ...) and is not
    // necessarily `i`, so capture whatever name is used.
    static const std::regex write(
        R"([A-Za-z_][A-Za-z_0-9]*\s*\[\s*attachmentIndex\s*\]\s*\[\s*([A-Za-z_][A-Za-z_0-9]*)\s*\]\s*=\s*([^;]+);)");
    std::smatch wm;
    const bool hadWrite = std::regex_search(src, wm, write);
    const std::string sample = hadWrite ? wm[0].str().substr(0, 100) : std::string();
    src = std::regex_replace(src, write, "mgOitWrite(attachmentIndex, $1, $2);");

    LOG_W_FORCE("[MG-OIT] rewrote '%s[%d]' write=%d sample='%s'", oldName.c_str(), count, hadWrite ? 1 : 0,
                sample.c_str())
    return src;
}

void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length) {
    LOG()
    shaderInfo.id = 0;
    shaderInfo.converted = "";
    shaderInfo.frag_data_changed_converted.clear();
    shaderInfo.frag_data_changed = 0;
    shader_uniform_defaults.erase(shader);
    size_t l = 0;
    for (int i = 0; i < count; i++)
        l += (length && length[i] >= 0) ? length[i] : strlen(string[i]);
    std::string glsl_src, essl_src;
    glsl_src.reserve(l + 1);
    if (length) {
        for (int i = 0; i < count; i++) {
            if (length[i] >= 0)
                glsl_src += std::string_view(string[i], length[i]);
            else
                glsl_src += string[i];
        }
    } else {
        for (int i = 0; i < count; i++) {
            glsl_src += string[i];
        }
    }

    // MC 26.3's OIT output array has to become scalar outputs before ESSL
    // translation; GLES 3.2 rejects the dynamic element index SPIRV-Cross emits.
    glsl_src = fix_renderpearl_oit_outputs(std::move(glsl_src));
    if (glsl_src.find("attachmentIndex") != std::string::npos)
        LOG_W_FORCE("[MG-OIT] raw shader has attachmentIndex, %zu bytes", glsl_src.size());

    bool is_sampler_buffer_emulated = hardware->emulate_texture_buffer && check_if_sampler_buffer_used(glsl_src);

    if (is_direct_shader(glsl_src.c_str())) {
        LOG_D("[INFO] [Shader] Direct shader source: ")
        LOG_D("%s", glsl_src.c_str())
        essl_src = glsl_src;
    } else {
        int glsl_version = getGLSLVersion(glsl_src.c_str());
        LOG_D("[INFO] [Shader] Shader source: ")
        LOG_D("%s", glsl_src.c_str())
        GLint shaderType;
        GLES.glGetShaderiv(shader, GL_SHADER_TYPE, &shaderType);
        int return_code = 0;
        std::vector<uniform_default_t> uniform_defaults;
        essl_src = GLSLtoGLSLES(glsl_src.c_str(), shaderType, hardware->es_version, glsl_version, return_code,
                                &uniform_defaults);

        if (essl_src.empty()) {
            LOG_E("Failed to convert shader %d.", shader)
            return;
        }
        if (!uniform_defaults.empty()) {
            LOG_D("[INFO] [Shader] %zu uniform default(s) kept for shader %u", uniform_defaults.size(), shader)
            shader_uniform_defaults[shader] = std::move(uniform_defaults);
        }
        LOG_D("\n[INFO] [Shader] Converted Shader source: \n%s", essl_src.c_str())
    }
    // Applies to both paths: MC 26.3 may hand us already-translated ESSL.
    essl_src = fix_renderpearl_oit_essl(std::move(essl_src));
    if (essl_src.find("attachmentIndex") != std::string::npos)
        LOG_W_FORCE("[MG-OIT] final still has attachmentIndex, %zu bytes", essl_src.size());
    if (!essl_src.empty()) {
        shaderInfo.id = shader;
        shaderInfo.converted = essl_src;
        const char* s[] = {essl_src.c_str()};
        GLES.glShaderSource(shader, count, s, nullptr);
        if (hardware->emulate_texture_buffer)
            shader_map_is_sampler_buffer_emulated[shader] = is_sampler_buffer_emulated;
    } else
        LOG_E("Failed to convert glsl.")
    CHECK_GL_ERROR
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    LOG()
    GLES.glGetShaderiv(shader, pname, params);
    if (global_settings.ignore_error >= IgnoreErrorLevel::Partial && pname == GL_COMPILE_STATUS && !*params) {
        GLchar infoLog[512];
        GLES.glGetShaderInfoLog(shader, 512, nullptr, infoLog);
        LOG_W_FORCE("Shader %d compilation failed: \n%s", shader, infoLog)
        LOG_W_FORCE("Now try to cheat.")
        *params = GL_TRUE;
    }
    CHECK_GL_ERROR
}

GLuint glCreateShader(GLenum shaderType) {
    if (global_settings.fsr1_setting != FSR1_Quality_Preset::Disabled && !fsrInitialized) {
        InitFSRResources();
    }

    LOG()
    LOG_D("glCreateShader(%s)", glEnumToString(shaderType))
    GLuint shader = GLES.glCreateShader(shaderType);
    if (shader != 0 && hardware->emulate_texture_buffer) shader_map_is_sampler_buffer_emulated[shader] = false;
    CHECK_GL_ERROR
    return shader;
}