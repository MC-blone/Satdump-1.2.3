#define SATDUMP_DLL_EXPORT 1
#include "satdump_vars.h"
#include <filesystem>
#include <algorithm>
#include <vector>
#if defined(__linux__)
#include <unistd.h>
#include <limits.h>
#endif

#if defined (__APPLE__)
#include <filesystem>
#include <mach-o/dyld.h>
#include <libgen.h>
#define LIBRARIES_SEARCH_PATH "/../Resources/"
#define RESOURCES_SEARCH_PATH "/../Resources/"
#elif defined (_WIN32)
#include <filesystem>
#include <Windows.h>
#include <shlwapi.h>
#define LIBRARIES_SEARCH_PATH "\\..\\lib\\satdump\\"
#define RESOURCES_SEARCH_PATH "\\..\\share\\satdump\\"
#endif


namespace
{
    bool is_directory_path(const std::filesystem::path &p)
    {
        std::error_code ec;
        return std::filesystem::is_directory(p, ec);
    }

    void add_unique_path(std::vector<std::string> &paths, const std::filesystem::path &p)
    {
        if (p.empty())
            return;
        std::error_code ec;
        std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
        if (ec)
            canon = p;
        std::string s = canon.string();
        if (s.empty())
            return;
        if (std::find(paths.begin(), paths.end(), s) == paths.end())
            paths.push_back(s);
    }

    std::string add_trailing_separator(std::string p)
    {
        if (!p.empty() && p.back() != '/' && p.back() != '\\')
            p += '/';
        return p;
    }

#if defined(__linux__)
    std::string get_linux_executable_dir()
    {
        char buf[PATH_MAX];
        ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len <= 0)
            return "";
        buf[len] = '\0';
        std::error_code ec;
        std::filesystem::path p = std::filesystem::weakly_canonical(std::filesystem::path(buf), ec);
        if (ec)
            p = std::filesystem::path(buf);
        return p.parent_path().string();
    }
#endif

    std::vector<std::string> build_resource_roots()
    {
        std::vector<std::string> roots;
        std::error_code ec;
        add_unique_path(roots, std::filesystem::current_path(ec));

#if defined(__linux__)
        std::string exe_dir = get_linux_executable_dir();
        if (!exe_dir.empty())
        {
            std::filesystem::path ep(exe_dir);
            add_unique_path(roots, ep);                         // portable layout: <exe_dir>/resources
            add_unique_path(roots, ep / "..");                  // build tree: <build>/../resources
            add_unique_path(roots, ep / ".." / "..");           // build/bin/../.. layout
            add_unique_path(roots, ep / ".." / "share" / "satdump");      // /usr/bin -> /usr/share/satdump
            add_unique_path(roots, ep / ".." / ".." / "share" / "satdump");
            add_unique_path(roots, ep / "share" / "satdump");             // portable root with share/satdump
        }
#endif

#if defined(__linux__)
        add_unique_path(roots, std::filesystem::path(RESOURCES_PATH));
        add_unique_path(roots, std::filesystem::path("/usr/share/satdump"));
        add_unique_path(roots, std::filesystem::path("/usr/local/share/satdump"));
#endif
        return roots;
    }

    std::vector<std::string> build_plugin_dirs()
    {
        std::vector<std::string> dirs;
        std::error_code ec;
        auto add_existing = [&](const std::filesystem::path &p)
        {
            if (is_directory_path(p))
                add_unique_path(dirs, p);
        };

        add_existing(std::filesystem::current_path(ec) / "plugins");

#if defined(__linux__)
        std::string exe_dir = get_linux_executable_dir();
        if (!exe_dir.empty())
        {
            std::filesystem::path ep(exe_dir);
            add_existing(ep / "plugins");
            add_existing(ep / ".." / "plugins");
            add_existing(ep / ".." / ".." / "plugins");
            add_existing(ep / ".." / "lib" / "satdump" / "plugins");
            add_existing(ep / ".." / "lib64" / "satdump" / "plugins");
            add_existing(ep / ".." / "share" / "satdump" / "plugins");
            add_existing(ep / "share" / "satdump" / "plugins");
            add_existing(ep / "lib" / "satdump" / "plugins");
            add_existing(ep / "lib64" / "satdump" / "plugins");

            // Multiarch layouts such as /usr/lib/x86_64-linux-gnu/satdump/plugins
            const std::filesystem::path lib_bases[] = {
                ep / "lib", ep / ".." / "lib", ep / ".." / ".." / "lib",
                std::filesystem::path("/usr/lib"), std::filesystem::path("/usr/local/lib")
            };
            for (const auto &base : lib_bases)
            {
                std::error_code base_ec;
                if (!std::filesystem::is_directory(base, base_ec))
                    continue;
                for (std::filesystem::directory_iterator it(base, base_ec), end; !base_ec && it != end; it.increment(base_ec))
                {
                    std::error_code dir_ec;
                    if (it->is_directory(dir_ec))
                        add_existing(it->path() / "satdump" / "plugins");
                }
            }
        }
        add_existing("/usr/lib/satdump/plugins");
        add_existing("/usr/lib64/satdump/plugins");
        add_existing("/usr/local/lib/satdump/plugins");
        add_existing("/usr/local/lib64/satdump/plugins");
        add_existing("/usr/share/satdump/plugins");
        add_existing("/usr/local/share/satdump/plugins");
#endif

#if defined(__linux__)
        add_existing(std::filesystem::path(LIBRARIES_PATH) / "plugins");
#endif
        return dirs;
    }
}

namespace satdump
{
#if defined (__APPLE__)
        std::string get_search_path(const char *target)
        {
            uint32_t bufsize = PATH_MAX;
            char exec_path[bufsize], ret_val[bufsize], search_dir[bufsize];
            char *exec_dir;
            _NSGetExecutablePath(exec_path, &bufsize);
            exec_dir = dirname(exec_path);
            strcpy(search_dir, exec_dir);
            strcat(search_dir, target);
            realpath(search_dir, ret_val);
            return std::string(ret_val) + "/";
        }
#elif defined (_WIN32)
        std::string get_search_path(const char *target)
        {
            char exe_path[MAX_PATH], ret_val[MAX_PATH];
            GetModuleFileNameA(NULL, exe_path, MAX_PATH);
            PathRemoveFileSpecA(exe_path);
            strcat_s(exe_path, MAX_PATH, target);
            PathCanonicalizeA(ret_val, exe_path);
            return std::string(ret_val);
        }
#endif

#if defined (__APPLE__) || defined (_WIN32)
        std::string init_res_path()
        {
            std::string search_dir = get_search_path(RESOURCES_SEARCH_PATH);
            if (std::filesystem::exists(search_dir) && std::filesystem::is_directory(search_dir))
                return search_dir;
            else
#ifdef _WIN32
                return get_search_path("\\");
#else
                return std::string(RESOURCES_PATH);
#endif
        }
        std::string init_lib_path()
        {
            std::string search_dir = get_search_path(LIBRARIES_SEARCH_PATH);
            if (std::filesystem::exists(search_dir) && std::filesystem::is_directory(search_dir))
                return search_dir;
            else
#ifdef _WIN32
                return get_search_path("\\");
#else
                return std::string(LIBRARIES_PATH);
#endif
        }
#elif defined (__ANDROID__)
        std::string init_res_path()
        {
            return "./";
        }
        std::string init_lib_path()
        {
            return "./";
        }
#elif defined (__linux__)
        std::string init_res_path()
        {
            const std::vector<std::string> &roots = getResourceSearchPaths();
            std::string best = "";
            int best_score = -1;

            for (const std::string &root : roots)
            {
                std::filesystem::path p(root);
                std::error_code ec;
                int score = 0;
                if (std::filesystem::is_directory(p / "resources", ec))
                    score += 2;
                if (std::filesystem::is_directory(p / "pipelines", ec))
                    score += 1;
                if (std::filesystem::exists(p / "satdump_cfg.json", ec))
                    score += 2;

                if (score > best_score)
                {
                    best_score = score;
                    best = root;
                }
            }

            if (best_score > 0)
                return add_trailing_separator(best);
            return std::string(RESOURCES_PATH);
        }
        std::string init_lib_path()
        {
            return std::string(LIBRARIES_PATH);
        }
#else
        std::string init_res_path()
        {
            return std::string(RESOURCES_PATH);
        }
        std::string init_lib_path()
        {
            return std::string(LIBRARIES_PATH);
        }
#endif
        std::string RESPATH = init_res_path();
        std::string LIBPATH = init_lib_path();

        const std::vector<std::string> &getResourceSearchPaths()
        {
            static const std::vector<std::string> paths = build_resource_roots();
            return paths;
        }

        const std::vector<std::string> &getPluginSearchPaths()
        {
            static const std::vector<std::string> paths = build_plugin_dirs();
            return paths;
        }
}