// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

struct TempDirectory {
    std::filesystem::path path;
    TempDirectory()
    {
        auto name = (std::filesystem::temp_directory_path() / "libft8multi-test.XXXXXXXX").string();
        if (!::mkdtemp(name.data())) throw std::runtime_error("Cannot create test directory");
        path = name;
    }

    ~TempDirectory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
};
