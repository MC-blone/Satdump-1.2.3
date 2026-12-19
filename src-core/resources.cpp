#include "resources.h"
#include <filesystem>
#include <vector>
#include <algorithm>
#include "satdump_vars.h"
#include "logger.h"

namespace resources
{
    static std::vector<std::string> getSearchRoots()
    {
        std::vector<std::string> roots = satdump::getResourceSearchPaths();
        if (!satdump::RESPATH.empty() &&
            std::find(roots.begin(), roots.end(), satdump::RESPATH) == roots.end())
            roots.push_back(satdump::RESPATH);
        return roots;
    }

    static bool findResourcePath(const std::string &resource, std::string &found)
    {
        for (const std::string &root : getSearchRoots())
        {
            std::filesystem::path candidate = std::filesystem::path(root) / "resources" / resource;
            std::error_code ec;
            if (std::filesystem::exists(candidate, ec))
            {
                found = candidate.string();
                return true;
            }
        }
        return false;
    }

    bool resourceExists(std::string resource)
    {
        std::string found;
        return findResourcePath(resource, found);
    }

    std::string getResourcePath(std::string resource)
    {
        std::string found;
        if (findResourcePath(resource, found))
            return found;

        logger->error("Resources " + resource + " does not exist!");
        if (std::filesystem::exists("resources"))
            return "resources/" + resource;
        else
            return satdump::RESPATH + "resources/" + resource;
    }
}