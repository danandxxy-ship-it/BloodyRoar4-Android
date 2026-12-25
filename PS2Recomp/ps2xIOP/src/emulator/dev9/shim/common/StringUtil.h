// ps2recomp: minimal stand-in for PCSX2's common/StringUtil.h (only what DEV9 uses).
#pragma once

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#endif

namespace StringUtil
{
    inline std::string StdStringFromFormat(const char *fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        char buffer[512];
        const int length = std::vsnprintf(buffer, sizeof(buffer), fmt, args);
        va_end(args);
        if (length < 0)
            return {};
        if (static_cast<size_t>(length) < sizeof(buffer))
            return std::string(buffer, static_cast<size_t>(length));
        std::string result(static_cast<size_t>(length), '\0');
        va_start(args, fmt);
        std::vsnprintf(result.data(), result.size() + 1u, fmt, args);
        va_end(args);
        return result;
    }

    inline std::vector<std::string_view> SplitString(std::string_view str, char delimiter, bool skipEmpty = true)
    {
        std::vector<std::string_view> result;
        size_t start = 0;
        while (start <= str.size())
        {
            size_t end = str.find(delimiter, start);
            if (end == std::string_view::npos)
                end = str.size();
            const std::string_view part = str.substr(start, end - start);
            if (!skipEmpty || !part.empty())
                result.push_back(part);
            start = end + 1;
        }
        return result;
    }

    inline size_t Strlcpy(char *dst, const char *src, size_t size)
    {
        const size_t length = std::strlen(src);
        if (size != 0)
        {
            const size_t copy = length < size - 1 ? length : size - 1;
            std::memcpy(dst, src, copy);
            dst[copy] = '\0';
        }
        return length;
    }

#ifdef _WIN32
    inline std::string WideStringToUTF8String(const std::wstring_view &str)
    {
        if (str.empty())
            return {};
        const int length = WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0, nullptr, nullptr);
        std::string result(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), result.data(), length, nullptr, nullptr);
        return result;
    }
#endif
}

#define TRANSLATE_STR(context, text) std::string(text)
