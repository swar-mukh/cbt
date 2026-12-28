#include "workspace/modification_identifier.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "workspace/project_config.hpp"
#include "workspace/util.hpp"
#include "compiler_toolchain.hpp"

namespace {
    using namespace workspace::modification_identifier;

    namespace cr = std::chrono;
    namespace fs = std::filesystem;

    using std::string;

    using DB = std::map<FileHash, SourceFile>;

    const string MAKEFILE_PATH{ ".internals/tmp/makefile" };
    const string TIMESTAMPS_PATH{ ".internals/timestamps.txt" };
    
    std::tuple<FileHash, fs::path> compute_hash_and_file_pair(const string& file_name) {
        const string normalised_file_name = workspace::util::get_platform_formatted_filename(file_name);
        const fs::path normalised_path = fs::path(normalised_file_name);

        return std::make_tuple(fs::hash_value(normalised_file_name), normalised_path);
    }

    std::size_t get_last_modified_timestamp(const fs::path& path) {
        return static_cast<std::size_t>(cr::duration_cast<cr::seconds>(fs::last_write_time(path).time_since_epoch()).count());
    }

    std::tuple<FileHash, SourceFile> parse_line(const string& line) {
        std::stringstream stream(line);

        FileHash hash;
        stream >> hash;

        stream.ignore(1);

        std::size_t last_modified_timestamp;
        stream >> last_modified_timestamp;

        stream.ignore(1);
        
        std::size_t compilation_start_timestamp;
        stream >> compilation_start_timestamp;

        stream.ignore(1);
        
        std::size_t compilation_end_timestamp;
        stream >> compilation_end_timestamp;

        stream.ignore(1);

        bool was_successful;
        stream >> was_successful;

        stream.ignore(1);

        return std::make_tuple(hash, SourceFile{
            .hash{ hash },
            .file_name{},
            .last_modified_timestamp{ last_modified_timestamp },
            .compilation_start_timestamp{ compilation_start_timestamp },
            .compilation_end_timestamp{ compilation_end_timestamp },
            .affected { false },
            .was_successful{ was_successful }
        });
    }

    DB read_internal_timestamps_file() {
        const string timestamps_file_name{ ".internals/timestamps.txt" };
        DB files_with_timestamps{};

        if (fs::exists(timestamps_file_name)) {
            std::ifstream timestamps_file(timestamps_file_name);
            string line;

            while (std::getline(timestamps_file, line)) {
                std::erase(line, '\r');

                if (line.empty() || line.starts_with(";")) {
                    continue;
                }

                const auto [hash, source_file] = parse_line(line);
                files_with_timestamps[hash] = source_file;
            }
        } else {
            throw std::runtime_error("Timestamps file '.internals/timestamps.txt' missing!");
        }

        return files_with_timestamps;
    }

    bool is_c_directory(const string& normalised_path) {
        #if defined(_WIN32) || defined(_WIN64)
        return normalised_path.starts_with("src\\c\\") || normalised_path == "src\\c";
        #else
        return normalised_path.starts_with("src/c/") || normalised_path == "src/c";
        #endif
    }

    void generate_makefile(const workspace::project_config::Project& project, const string& path, const bool compile_as_dependency = false) {
        string files{ path + "/*.cpp " };
        const string SEPARATOR{ fs::path::preferred_separator };

        for (auto dir_entry = fs::recursive_directory_iterator(path); dir_entry != fs::recursive_directory_iterator(); ++dir_entry) {
            const string normalised_path{ workspace::util::get_platform_formatted_filename(dir_entry->path().string()) };

            if (fs::is_directory(*dir_entry)) {
                const string file_extension{ is_c_directory(normalised_path) ? ".c" : ".cpp" };

                const int files_count = std::count_if(
                    fs::directory_iterator(dir_entry->path()),
                    {}, 
                    [&file_extension](auto& entry){ return entry.is_regular_file() && entry.path().string().ends_with(file_extension); }
                );

                if (files_count != 0) {
                    files += normalised_path + SEPARATOR + "*" + file_extension + " ";
                }
            }
        }

        if (fs::exists(MAKEFILE_PATH)) {
            fs::remove(MAKEFILE_PATH);
        }

        const int result = compiler_toolchain::generate_makefile(project, files, compile_as_dependency);

        if (result != 0) {
            throw std::runtime_error("Could not compile project!");
        }
    }

    RawDependencyTree parse_makefile() {
        const string makefile_name{ MAKEFILE_PATH };

        if (fs::exists(makefile_name)) {
            std::ifstream makefile(makefile_name);
            string line;

            RawDependencyTree cpp_pov;

            bool keep_continuing{ false };
            string current_file{""};
            const string DELIMITER{ ": " };

            #if defined(_WIN32) || defined(_WIN64)
            const std::regex pattern("([\\w\\/\\.\\-\\\\]+)");
            #else
            const std::regex pattern("([\\w\\/\\.\\-]+)");
            #endif

            while (std::getline(makefile, line)) {
                std::erase(line, '\r');

                if (line.empty()) {
                    continue;
                }

                const auto start_index{ line.find(DELIMITER) };

                if (start_index != line.npos) {
                    line = line.substr(start_index + 2);
                }

                if (line.ends_with("\\")) {
                    keep_continuing = true;
                } else {
                    keep_continuing = false;
                }

                const std::sregex_iterator words = std::sregex_iterator(line.begin(), line.end(), pattern);

                for (std::sregex_iterator match = words; match != std::sregex_iterator(); ++match) {
                    const string file = match->str();

                    if (file.ends_with("/SDKSettings.json")) {
                        continue;
                    }

                    if (current_file.empty()) {
                        #if defined(_WIN32) || defined(_WIN64)
                        current_file = std::regex_replace(file, std::regex("\\\\"), "/");
                        #else
                        current_file = file;
                        #endif

                        cpp_pov[current_file] = {};
                    } else {
                        if (!file.ends_with(".c") && !file.ends_with(".cpp") && !file.starts_with("tests")) {
                            #if defined(_WIN32) || defined(_WIN64)
                            if (file == "\\") {
                                continue;
                            }
                            #endif

                            cpp_pov[current_file].push_back(file);
                        }
                    }
                }

                if (!keep_continuing) {
                    current_file.clear();
                }
            }

            for (const auto& [file, dependencies]: cpp_pov) {
                if ((file.starts_with("src/c/")) && !file.ends_with(".c")) {
                    throw std::runtime_error("'src/c/' directory can only host C implementation files having '.c' extension (while resolving '" + file + "')");
                } else if (!file.starts_with("src/c/") && !file.ends_with(".cpp")) {
                    throw std::runtime_error("C++ implementation files must have '.cpp' extension (while resolving '" + file + "')");
                } else if (file.starts_with("tests/unit_tests/") && !file.ends_with(".cpp")) {
                    throw std::runtime_error("Test files must be C++ files and have '.cpp' extension (while resolving '" + file + "')");
                }

                for (const string& dependency: dependencies) {
                    if (file.starts_with("src/c/") && !dependency.ends_with(".h")) {
                        throw std::runtime_error("C implementation files can only include C header files having '.h' extension (while including '" + dependency + "' for '" + file + "')");
                    } else if (dependency.starts_with("headers/c/") && !dependency.ends_with(".h")) {
                        throw std::runtime_error("'headers/c/' directory can only host C header files having '.h' extension (while including '" + dependency + "' for '" + file + "')");
                    } else if (!dependency.starts_with("headers/c/") && !dependency.ends_with(".hpp")) {
                        throw std::runtime_error("C++ header files must have '.hpp' extension (while including '" + dependency + "' for '" + file + "')");
                    }
                }
            }

            return cpp_pov;
        } else {
            throw std::runtime_error("Makefile '.internals/tmp/makefile' missing!");
        }
    }

    RawDependencyTree convert_to_hpp_pov(const RawDependencyTree& cpp_pov) {
        RawDependencyTree hpp_pov;

        for (auto const& [file, dependencies]: cpp_pov) {
            for (auto const& dependency: dependencies) {
                if (!hpp_pov.contains(dependency)) {
                    hpp_pov[dependency] = { file };
                } else {
                    hpp_pov[dependency].push_back(file);
                }
            }
        }

        return hpp_pov;
    }
   
    SourceFile get_or_construct_source_file(const string& file_name, DB& timestamps_history) {
        const auto [hash, file_path] = compute_hash_and_file_pair(file_name);

        if (timestamps_history.contains(hash)) {
            SourceFile source_file = timestamps_history[hash];

            const FileHash file_last_modified_timestamp = get_last_modified_timestamp(file_path);

            source_file.file_name = workspace::util::get_platform_formatted_filename(file_path);
            
            if ((file_last_modified_timestamp > source_file.last_modified_timestamp)
                || ((source_file.file_name.ends_with(".c") || source_file.file_name.ends_with(".cpp"))
                    && (!source_file.was_successful || file_last_modified_timestamp > source_file.compilation_end_timestamp))
            ) {
                source_file.affected = true;
            }
            
            source_file.last_modified_timestamp = file_last_modified_timestamp;

            return source_file;
        } else {
            return SourceFile{
                .hash{ hash },
                .file_name{ workspace::util::get_platform_formatted_filename(file_path) },
                .last_modified_timestamp{ get_last_modified_timestamp(file_path) },
                .compilation_start_timestamp{ static_cast<std::size_t>(0) },
                .compilation_end_timestamp{ static_cast<std::size_t>(0) },
                .affected { true },
                .was_successful{ false }
            };
        }
    }

    SourceFiles construct_annotated_list_of_source_files(
        RawDependencyTree& hpp_pov,
        DB& timestamps_history
    ) {
        SourceFiles bucket{};
        
        for (auto& [header_file, dependants]: hpp_pov) {
            SourceFile hpp_file{ get_or_construct_source_file(header_file, timestamps_history) };
            bucket.insert(hpp_file);

            for (const auto& dependant: dependants) {
                SourceFile cpp_file{ get_or_construct_source_file(dependant, timestamps_history) };

                if (hpp_file.affected) {
                    cpp_file.affected = true;
                }

                if (!bucket.contains(cpp_file)) {
                    bucket.insert(cpp_file);
                } else {
                    if (auto existing_file = bucket.find(cpp_file); existing_file != bucket.end()) {
                        if (!existing_file->affected && hpp_file.affected) {
                            existing_file->affected = true;
                        }
                    }
                }
            }
        }

        return bucket;
    }
    
    RawDependencyTree get_source_files_with_dependants(const workspace::project_config::Project& project, const string& path, const bool compile_as_dependency = false) {
        generate_makefile(project, path, compile_as_dependency);

        RawDependencyTree cpp_pov = parse_makefile();

        std::set<string> unresolved_dependencies;

        for (const auto& [file, dependencies]: cpp_pov) {
            for (const string& dependency: dependencies) {
                if (dependency.starts_with("dependencies/")) {
                    const size_t start_index { dependency.find_first_of("/") };
                    const size_t stop_index { dependency.find_first_of("/", start_index + 1) };

                    const string parsed_dependency{ dependency.substr(start_index + 1, stop_index - start_index - 1) };

                    if (!project.dependencies.contains(parsed_dependency)) {
                        std::cout << "[ERROR] No such dependency '" << parsed_dependency << "' (while including '" << dependency << "' in file '" << file << "')\n";
                        unresolved_dependencies.insert(parsed_dependency);
                    }
                }
            }
        }

        fs::remove(MAKEFILE_PATH);

        if (unresolved_dependencies.size() != 0) {
            std::cout << "\n";
            throw std::runtime_error("Unresolved dependencies found! Either add them to 'project.cfg' or remove them from inclusion in respective files."); 
        }

        return cpp_pov;
    }
}

namespace workspace::modification_identifier {
    std::size_t get_current_fileclock_timestamp() {
        return static_cast<std::size_t>(cr::duration_cast<cr::seconds>(cr::file_clock::now().time_since_epoch()).count());
    }

    RawDependencyTree get_files_to_test(const workspace::project_config::Project& project) {
        RawDependencyTree cpp_pov = get_source_files_with_dependants(project, "tests/unit_tests");
        RawDependencyTree tree;

        #if defined(_WIN32) || defined(_WIN64)
        const string EXTENSION{ ".exe" };
        #else
        const string EXTENSION{ "" };
        #endif
        
        for (auto const& [file, dependencies]: cpp_pov) {
            const fs::path file_path{ file };

            const fs::path scoped_directory_of_file = fs::relative(fs::path{ file }.parent_path(), "tests/unit_tests");
            const fs::path corresponding_source_file = fs::path(
                "src"
                / scoped_directory_of_file
                / fs::path(file)
                    .filename()
                    .replace_extension(file.starts_with("tests/unit_tests/c/") ? "c" : "cpp")
            );
            const fs::path corresponding_binary = fs::path("build/test_binaries/unit_tests" / scoped_directory_of_file / fs::path(file).stem().replace_extension(EXTENSION));

            if (!fs::exists(corresponding_binary)
                || (get_last_modified_timestamp(file_path) > get_last_modified_timestamp(corresponding_binary))
                || (get_last_modified_timestamp(corresponding_source_file) > get_last_modified_timestamp(corresponding_binary))
            ) {
                tree[file] = dependencies;
                continue;
            }

            for (auto const& dependency: dependencies) {
                if (get_last_modified_timestamp(fs::path(dependency)) > get_last_modified_timestamp(corresponding_binary)) {
                    tree[file] = dependencies;
                    break;
                }
            }
        }

        return tree;
    }

    SourceFiles list_all_files_annotated(const workspace::project_config::Project& project, const bool compile_as_dependency) {
        DB timestamps_history = read_internal_timestamps_file();

        RawDependencyTree cpp_pov = get_source_files_with_dependants(project, "src", compile_as_dependency);
        RawDependencyTree hpp_pov = convert_to_hpp_pov(cpp_pov);

        SourceFiles bucket = construct_annotated_list_of_source_files(hpp_pov, timestamps_history);

        return bucket;
    }

    void persist_annotations(const SourceFiles& bucket) {
        if (fs::exists(TIMESTAMPS_PATH)) {
            fs::remove(TIMESTAMPS_PATH);
        }

        std::ofstream file_to_write(TIMESTAMPS_PATH);

        file_to_write << "; CBT generated. DO NOT EDIT!\n";

        for(auto const& source_file: bucket) {
            file_to_write << source_file.hash
                << "," << source_file.last_modified_timestamp
                << "," << source_file.compilation_start_timestamp
                << "," << source_file.compilation_end_timestamp
                << "," << source_file.was_successful << "\n";
        }
        
        file_to_write.close();
    }
}
