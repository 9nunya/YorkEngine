#include "render/shader.hxx"

#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
    shaderc_shader_kind toShaderKind(york::render::ShaderStage stage) {
        switch (stage) {
            case york::render::ShaderStage::Vertex:
                return shaderc_vertex_shader;
            case york::render::ShaderStage::Fragment:
                return shaderc_fragment_shader;
            case york::render::ShaderStage::Compute:
                return shaderc_compute_shader;
        case york::render::ShaderStage::VertexAndFragment:
                return shaderc_vertex_shader; // not a compilation target of its own
        }
        return shaderc_vertex_shader;
    }
}

namespace york::render {
    ShaderCompiler::ShaderCompiler()
        : compiler_{shaderc_compiler_initialize()} {
        if (compiler_ == nullptr)
            throw std::runtime_error("Failed to initialise the shader compiler");
    }

    ShaderCompiler::~ShaderCompiler() {
        if (compiler_ != nullptr)
            shaderc_compiler_release(compiler_);
    }

    std::vector<uint32_t> ShaderCompiler::compile(std::string_view glsl,
                                                   ShaderStage stage,
                                                   std::string_view name) const {
        shaderc_compile_options_t options = shaderc_compile_options_initialize();
        shaderc_compile_options_set_source_language(options, shaderc_source_language_glsl);
        shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan,
                                                shaderc_env_version_vulkan_1_2);
        shaderc_compile_options_set_generate_debug_info(options);
        shaderc_compile_options_set_auto_bind_uniforms(options, true);

        const std::string source{glsl};
        const std::string sourceName{name};
        const std::string entryPoint{"main"};

        shaderc_compilation_result_t result = shaderc_compile_into_spv(
            compiler_,
            source.c_str(),
            source.size(),
            toShaderKind(stage),
            sourceName.c_str(),
            entryPoint.c_str(),
            options);

        shaderc_compile_options_release(options);

        if (result == nullptr) return {};

        if (shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success) {
            std::cerr << "shader compilation of \"" << sourceName << "\" failed: "
                      << shaderc_result_get_error_message(result) << '\n';
            shaderc_result_release(result);
            return {};
        }

        const auto *bytes = reinterpret_cast<const uint32_t *>(shaderc_result_get_bytes(result));
        const size_t byteCount = shaderc_result_get_length(result);

        std::vector<uint32_t> spirv(bytes, bytes + byteCount / sizeof(uint32_t));

        shaderc_result_release(result);
        return spirv;
    }

    namespace {
        void expandInto(std::string_view glsl, const std::filesystem::path &directory,
                        std::set<std::string> &included, std::string &out, const int depth) {
            if (depth > 16)
                throw std::runtime_error("shader includes nest too deeply");
            std::size_t lineNumber = 0;
            std::size_t start = 0;
            while (start <= glsl.size()) {
                const std::size_t end = glsl.find('\n', start);
                const std::string_view line = glsl.substr(start, end == std::string_view::npos ? glsl.size() - start : end - start);
                ++lineNumber;
                const std::size_t first = line.find_first_not_of(" \t");
                if (first != std::string_view::npos && line.substr(first).starts_with("#include")) {
                    const std::size_t open = line.find('"');
                    const std::size_t close = open == std::string_view::npos ? open : line.find('"', open + 1);
                    if (open == std::string_view::npos || close == std::string_view::npos)
                        throw std::runtime_error("malformed shader #include: " + std::string{line});
                    const std::string name{line.substr(open + 1, close - open - 1)};
                    if (included.insert(name).second) {
                        std::ifstream file{directory / name, std::ios::binary};
                        if (!file)
                            throw std::runtime_error("shader include not found: " + (directory / name).string());
                        std::ostringstream contents;
                        contents << file.rdbuf();
                        out += "#line 1\n";
                        expandInto(contents.str(), directory, included, out, depth + 1);
                        out += "\n#line " + std::to_string(lineNumber + 1) + "\n";
                    }
                } else {
                    out.append(line);
                    out += '\n';
                }
                if (end == std::string_view::npos)
                    break;
                start = end + 1;
            }
        }
    }

    std::string expandIncludes(const std::string_view glsl, const std::filesystem::path &directory) {
        std::set<std::string> included;
        std::string out;
        out.reserve(glsl.size());
        expandInto(glsl, directory, included, out, 0);
        return out;
    }
}
