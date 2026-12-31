#include "workspace/dependencies_manager.hpp"

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "workspace/project_config.hpp"
#include "workspace/scaffold.hpp"
#include "workspace/util.hpp"
#include "commands.hpp"

namespace {
    using namespace workspace::dependencies_manager;

    namespace fs = std::filesystem;
    
    using namespace workspace::project_config;

    class HostProject {
    public:
        explicit HostProject(const Project& project): project(project) {}

        bool is_dependency_toolchain_compatible(const Project& dependency) const {
            if (project.project_type == ProjectType::APPLICATION) {
                return dependency.supported_toolchains.contains(project.toolchain);
            } else {
                return std::ranges::any_of(
                    project.supported_toolchains,
                    [&dependency](const Toolchain& toolchain) { 
                        return dependency.supported_toolchains.contains(toolchain);
                    }
                );
            }
        }

    private:
        Project project;
    };

    class ScopedWorkingDirectory {
    public:
        explicit ScopedWorkingDirectory(const fs::path& directory): original_directory(fs::current_path()) {
            fs::current_path(directory);
        }

        ~ScopedWorkingDirectory() {
            std::error_code error;
            fs::current_path(original_directory, error);
        }

        ScopedWorkingDirectory(const ScopedWorkingDirectory&) = delete;
        ScopedWorkingDirectory& operator=(const ScopedWorkingDirectory&) = delete;

    private:
        fs::path original_directory;
    };

    std::optional<HostProject> HOST_PROJECT;

    Project get_project_information(const fs::path& dependency) {
        const ScopedWorkingDirectory working_directory{ dependency };

        return convert_cfg_to_model(std::make_optional(dependency));
    }

    using LocalDependencies = std::map<SurfaceDependency, Project, SurfaceDependencyComparator>;

    std::optional<SurfaceDependency> get_identity_from_directory_name(const std::string& directory_name) {
        const size_t separator_position{ directory_name.rfind('@') };

        if (separator_position == std::string::npos || separator_position == 0 || separator_position == (directory_name.length() - 1)) {
            return std::nullopt;
        }

        return SurfaceDependency{
            .alias{ directory_name.substr(0, separator_position) },
            .version{ directory_name.substr(separator_position + 1) }
        };
    }

    LocalDependencies list_all_dependencies_available_locally() {
        LocalDependencies dependencies;

        for (const auto& entry: fs::directory_iterator(fs::path("dependencies"))) {
            if (!fs::is_directory(entry)) {
                continue;
            }

            const auto identity{ get_identity_from_directory_name(entry.path().filename().string()) };

            if (identity.has_value()) {
                dependencies.emplace(identity.value(), get_project_information(entry.path()));
            }
        }

        return dependencies;
    }

    const std::string FILE_PROTOCOL{ "file://" };

    bool is_local(const SurfaceDependency& dependency) {
        return dependency.url.starts_with(FILE_PROTOCOL);
    }

    fs::path get_local_path(const SurfaceDependency& dependency) {
        return fs::path{ dependency.url.substr(FILE_PROTOCOL.length()) };
    }

    fs::path normalise(const fs::path& path) {
        const fs::path normalised_path{ path.lexically_normal() };

        return normalised_path.has_filename() ? normalised_path : normalised_path.parent_path();
    }

    SurfaceDependencies relocate_local_dependencies(const SurfaceDependency& parent, const SurfaceDependencies& dependencies) {
        SurfaceDependencies relocated_dependencies;

        for (SurfaceDependency dependency: dependencies) {
            if (is_local(dependency)) {
                const std::string error_location{ " (while resolving '" + dependency_to_string(dependency) + "' required by '" + dependency_to_string(parent) + "')" };

                if (!is_local(parent)) {
                    throw std::runtime_error("Remote dependency cannot have a local dependency" + error_location);
                }

                const fs::path parent_path{ normalise(get_local_path(parent)) };
                const fs::path dependency_path{ normalise(parent_path / get_local_path(dependency)) };

                if (dependency_path == parent_path) {
                    throw std::runtime_error("Self-referencing dependency disallowed" + error_location);
                }

                dependency.url = FILE_PROTOCOL + dependency_path.generic_string();
            }

            relocated_dependencies.insert(dependency);
        }

        return relocated_dependencies;
    }

    Project fetch(const SurfaceDependency& dependency) {
        const std::string versioned_name{ dependency_to_string(dependency) };
        const std::string dependency_path{ "dependencies/" + versioned_name };

        const bool filesystem_resolution{ is_local(dependency) };

        std::string error;
        Project project;

        if (fs::exists(dependency_path)) {
            fs::remove_all(dependency_path);
        }

        if (filesystem_resolution) {
            const fs::path dependency_directory{ get_local_path(dependency) };

            if (fs::is_symlink(dependency_directory)) {
                error = "Symbolic link disallowed for local dependency resolution (while resolving '" + versioned_name + "')";
            } else if (!fs::exists(dependency_directory) || !fs::is_directory(dependency_directory)) {
                error = "Could not resolve local dependency '" + versioned_name + "' from path '" + dependency_directory.string() + "'";
            } else if (fs::equivalent(dependency_directory, fs::current_path())) {
                error = "Self-referencing dependency disallowed (while resolving '" + versioned_name + "')";
            } else {
                project = get_project_information(dependency_directory);

                if (project.version != dependency.version) {
                    error = "Project version mismatch with that provided in dependency declaration (while locally resolving '" + versioned_name + "')";
                } else if (project.project_type != workspace::project_config::ProjectType::LIBRARY) {
                    error = "Project is not a library (while resolving '" + versioned_name + "')";
                } else if (!HOST_PROJECT->is_dependency_toolchain_compatible(project)) {
                    error = "Incompatible toolchain (while resolving '" + versioned_name + "')";
                } else {
                    std::cout << "[COPY] " << dependency_directory << "\n\n";
                    fs::copy(dependency_directory, dependency_path, fs::copy_options::recursive);
                }
            }
        } else {
            const std::string downloaded_file_prefix{ ".internals/tmp/" + versioned_name };

            const std::string downloaded_file{ downloaded_file_prefix + ".tar.gz" };
            const std::string extracted_directory{ downloaded_file_prefix + "__extracted" };

            const std::string download_command{ "curl -L " + dependency.url + " -o " + downloaded_file };
            const std::string extract_command{ "tar -xzf " + downloaded_file + " -C " + extracted_directory + " --strip-components=1"};

            std::cout << "[EXECUTE] " << download_command << "\n\n";

            if (system(download_command.c_str()) == 0) {
                std::cout << "\n[EXECUTE] " << extract_command << "\n\n";

                fs::create_directory(extracted_directory);
                
                if (system(extract_command.c_str()) == 0) {
                    project = get_project_information(extracted_directory);

                    if (project.version != dependency.version) {
                        error = "Project version mismatch with that provided in dependency declaration (while resolving '" + versioned_name + "')";
                    } else if (project.project_type != workspace::project_config::ProjectType::LIBRARY) {
                        error = "Project is not a library (while resolving '" + versioned_name + "')";
                    } else if (!HOST_PROJECT->is_dependency_toolchain_compatible(project)) {
                        error = "Incompatible toolchain (while resolving '" + versioned_name + "')";
                    } else {
                        fs::rename(extracted_directory, dependency_path);
                    }
                } else {
                    error = "Could not extract '" + versioned_name + "'";
                }
            } else {
                error = "Could not fetch '" + versioned_name + "' from '" + dependency.url + "'";
            }
            
            fs::remove(downloaded_file);

            if (fs::exists(extracted_directory)) {
                fs::remove_all(extracted_directory);
            }
        }

        if (error != "") {
            throw std::runtime_error(error);
        } else {
            return project;
        }
    }

    SurfaceDependencies get_transitive_dependencies(const SurfaceDependency& dependency, const LocalDependencies& locally_stored_dependencies) {
        if (const auto entry = locally_stored_dependencies.find(dependency); entry != locally_stored_dependencies.end()) {
            return entry->second.dependencies;
        } else {
            return fetch(dependency).dependencies;
        }
    }

    bool have_same_source(const SurfaceDependency& lhs, const SurfaceDependency& rhs) {
        if (lhs.url == rhs.url) {
            return true;
        }

        if (!lhs.url.starts_with("file://") || !rhs.url.starts_with("file://")) {
            return false;
        }

        const size_t LITERAL_LENGTH_OF_FILE_PROTOCOL{ std::string("file://").length() };
        std::error_code error;

        return fs::equivalent(
            fs::path{ lhs.url.substr(LITERAL_LENGTH_OF_FILE_PROTOCOL) },
            fs::path{ rhs.url.substr(LITERAL_LENGTH_OF_FILE_PROTOCOL) },
            error
        );
    }

    void linearise(const SurfaceDependencies& dependencies, std::map<SurfaceDependency, int, SurfaceDependencyComparator>& dependency_frequency, const LocalDependencies& locally_stored_dependencies) {
        for (const auto& dependency: dependencies) {
            const auto visited_dependency{ dependency_frequency.find(dependency) };
            const bool is_visited{ visited_dependency != dependency_frequency.end() };

            if (is_visited && !have_same_source(visited_dependency->first, dependency)) {
                throw std::runtime_error("Conflicting sources '" + visited_dependency->first.url + "' and '" + dependency.url + "' found for dependency '" + dependency_to_string(dependency) + "'. Use a different alias for one of them.");
            }

            dependency_frequency[dependency]++;

            if (!is_visited) {
                const SurfaceDependencies transitive_dependencies{ relocate_local_dependencies(
                    dependency,
                    get_transitive_dependencies(dependency, locally_stored_dependencies)
                )};

                linearise(transitive_dependencies, dependency_frequency, locally_stored_dependencies);
            }
        }
    }

    void ensure_alias_refers_to_single_library(const std::map<SurfaceDependency, int, SurfaceDependencyComparator>& dependency_frequency) {
        std::map<std::string, std::pair<std::string, std::string>> libraries;

        for (const auto& [dependency, _]: dependency_frequency) {
            const std::string versioned_name{ dependency_to_string(dependency) };
            const std::string library_name{ get_project_information(fs::path("dependencies") / versioned_name).name };

            const auto [entry, is_inserted]{ libraries.try_emplace(dependency.alias, library_name, versioned_name) };
            const auto& [existing_library_name, existing_versioned_name]{ entry->second };

            if (!is_inserted && existing_library_name != library_name) {
                throw std::runtime_error("Alias '" + dependency.alias + "' refers to different libraries '" + existing_library_name + "' (as '" + existing_versioned_name + "') and '" + library_name + "' (as '" + versioned_name + "'). Use a different alias for one of them.");
            }
        }
    }

    SurfaceDependencies resolve_versions(const std::map<SurfaceDependency, int, SurfaceDependencyComparator>& dependency_frequency) {
        std::map<std::string, SurfaceDependency> bucket;
        SurfaceDependencies resolved_dependencies;

        for (const auto& [dependency, count]: dependency_frequency) {
            const auto entry{ bucket.find(dependency.alias) };

            if (entry == bucket.end()) {
                bucket[dependency.alias] = dependency;
            } else {
                const auto existing_parsed_date{ workspace::util::parse_date(entry->second.version) };
                const auto candidate_parsed_date{ workspace::util::parse_date(dependency.version) };

                if (candidate_parsed_date > existing_parsed_date) {
                    entry->second = dependency;
                }
            }
        }

        for (const auto& [_, dependency]: bucket) {
            resolved_dependencies.insert(dependency);
        }

        return resolved_dependencies;
    }

    void remove_unnecessary_dependencies(const std::map<SurfaceDependency, int, SurfaceDependencyComparator>& dependency_frequency, const LocalDependencies& locally_stored_dependencies) {
        for (const auto& [identity, _]: locally_stored_dependencies) {
            if (!dependency_frequency.contains(identity)) {
                workspace::scaffold::remove_dependency(identity.alias, identity.version);
            }
        }
    }

    void remove_outdated_binaries(const SurfaceDependencies& resolved_dependencies) {
        for (const auto& dependency: resolved_dependencies) {
            const fs::path selected_headers{ fs::path("dependencies") / dependency_to_string(dependency) / "headers" };
            const fs::path linked_headers{ fs::path(".internals/dh_symlinks") / dependency.alias };

            std::error_code error;

            if (!fs::equivalent(selected_headers, linked_headers, error)) {
                fs::remove_all(fs::path("build/dependencies") / dependency.alias);
            }
        }
    }

    void create_header_symlinks(const SurfaceDependencies& resolved_dependencies) {
        const fs::path project_root{ fs::current_path() };
        const fs::path symlink_path{ project_root / ".internals/dh_symlinks" };

        for (const auto& dependency: resolved_dependencies) {
            if (fs::exists(symlink_path / dependency.alias) || fs::is_symlink(symlink_path / dependency.alias)) {
                fs::remove(symlink_path / dependency.alias);
            }
            
            #if defined(_WIN32) || defined(_WIN64)
            std::wstring cmd = L"mklink /J \"" +
                (symlink_path / dependency.alias).make_preferred().wstring() + L"\\\" \"" +
                (project_root / L"dependencies" / dependency_to_string(dependency) / L"headers").make_preferred().wstring() + L"\"";
                
            system(std::string(cmd.begin(), cmd.end()).c_str());
            #else
            fs::create_directory_symlink(project_root / "dependencies" / dependency_to_string(dependency) / "headers", symlink_path / dependency.alias);
            #endif
        }
    }

    int compile_uncompiled_dependencies(const SurfaceDependencies& resolved_dependencies) {
        fs::path project_root{ fs::current_path() };
        int compiled_dependencies_count{ 0 };

        for (const auto& dependency: resolved_dependencies) {
            if (!fs::exists(project_root / "build/dependencies" / dependency.alias)) {
                const std::string versioned_name{ dependency_to_string(dependency) };

                fs::path dependency_root{ project_root / "dependencies" / versioned_name };
                fs::path dependency_build_root{ dependency_root / "build/binaries" };
                fs::path lifted_build_root{ project_root / "build/dependencies" / dependency.alias };
                
                {
                    const ScopedWorkingDirectory working_directory{ dependency_root };

                    std::cout << "[DEPENDENCY] " << versioned_name << "\n\n";

                    commands::compile_project(true);

                    std::cout << "\n";
                }

                fs::rename(dependency_build_root, lifted_build_root);

                workspace::scaffold::make_dependency_pristine(versioned_name);

                compiled_dependencies_count++;
            }
        }

        return compiled_dependencies_count;
    }

    void update_lockfile(const SurfaceDependencies& resolved_dependencies) {
        std::ofstream file_to_write("dependencies.lock");

        for (const auto& dependency: resolved_dependencies) {
            file_to_write << dependency_to_string(dependency, false) << "\n";
        }
        
        file_to_write.close();
    }

    void update_project_cfg(const Project& project, const SurfaceDependencies& resolved_dependencies) {
        Project updated_project{ project };
        bool has_update{ false };

        for (const auto& resolved_dependency: resolved_dependencies) {
            for (const auto& dependency: updated_project.dependencies) {
                if (resolved_dependency.alias == dependency.alias) {
                    if (resolved_dependency.version != dependency.version) {
                        has_update = true;

                        updated_project.dependencies.erase(dependency);
                        updated_project.dependencies.insert(resolved_dependency);
                    }
                }
            }
        }

        if (has_update) {
            std::ofstream file_to_write("project.cfg");
            file_to_write << convert_model_to_cfg(updated_project, true, true);
            file_to_write.close();
        }
    }

    void undo_dependency_resolution(const LocalDependencies& locally_stored_dependencies) {
        for (const auto& entry: fs::directory_iterator(fs::path(".internals/tmp"))) {
            if (entry.is_regular_file()) {
                if (entry.path().filename().string().ends_with(".tar.gz")) {
                    fs::remove(entry);
                }
            } else if (entry.is_directory()) {
                if (entry.path().filename().string().ends_with("__extracted")) {
                    fs::remove_all(entry);
                }
            }
        }

        const std::vector<std::pair<fs::path, bool>> directories{
            { fs::path(".internals/dh_symlinks"), false },
            { fs::path("build/dependencies"), false },
            { fs::path("dependencies"), true }
        };

        for (const auto& [directory, is_named_with_version]: directories) {
            for (const auto& entry: fs::directory_iterator(directory)) {
                const std::string file_name{ entry.path().filename().string() };

                const bool is_stale_item_present{ std::ranges::any_of(
                    locally_stored_dependencies,
                    [&file_name, is_named_with_version](const auto& locally_stored_dependency) {
                        const SurfaceDependency& identity{ locally_stored_dependency.first };

                        return file_name == (is_named_with_version ? dependency_to_string(identity) : identity.alias);
                    }
                )};
            
                if (!is_stale_item_present) {
                    if (entry.is_symlink()) {
                        fs::remove(entry);
                    } else if (entry.is_directory()) {
                        fs::remove_all(entry);
                    }
                }
            }
        }
    }
}

namespace workspace::dependencies_manager {
    void resolve_dependencies(const Project& project) {
        HOST_PROJECT.emplace(project);

        const LocalDependencies locally_stored_dependencies{ list_all_dependencies_available_locally() };

        try {
            std::map<SurfaceDependency, int, SurfaceDependencyComparator> dependency_frequency;

            linearise(project.dependencies, dependency_frequency, locally_stored_dependencies);

            ensure_alias_refers_to_single_library(dependency_frequency);

            const SurfaceDependencies resolved_dependencies{ resolve_versions(dependency_frequency) };

            remove_unnecessary_dependencies(dependency_frequency, locally_stored_dependencies);
            remove_outdated_binaries(resolved_dependencies);
            create_header_symlinks(resolved_dependencies);

            const int compiled_dependencies_count{ compile_uncompiled_dependencies(resolved_dependencies) };

            if (compiled_dependencies_count == 0) {
                if (project.dependencies.empty() && resolved_dependencies.empty()) {
                    std::cout << "[INFO] No dependencies found.\n";
                } else {
                    std::cout << "[INFO] All dependencies are up-to-date!\n";
                }
            } else {
                update_lockfile(resolved_dependencies);
                update_project_cfg(project, resolved_dependencies);

                std::cout << "[INFO] Compiled " << compiled_dependencies_count << " new dependencies.\n";
            }
        } catch(const std::exception& e) {
            undo_dependency_resolution(locally_stored_dependencies);
            throw;
        }
    }
}
