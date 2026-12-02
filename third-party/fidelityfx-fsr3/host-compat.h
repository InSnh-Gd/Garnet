#ifndef GARNET_FFX_HOST_COMPAT_H
#define GARNET_FFX_HOST_COMPAT_H

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <locale>

#ifdef __clang__
#pragma clang diagnostic ignored "-Wunknown-warning-option"
#endif
using std::abs;

#ifndef _WIN32
#define __declspec(x)
#endif
#define _countof(array) std::size(array)
#define sprintf_s std::snprintf

inline int wcscpy_s(wchar_t *destination, size_t capacity, const wchar_t *source) {
    const size_t length = std::wcslen(source);
    if (length >= capacity) return ERANGE;
    std::wmemcpy(destination, source, length + 1);
    return 0;
}

template <size_t capacity>
int wcscpy_s(wchar_t (&destination)[capacity], const wchar_t *source) {
    return wcscpy_s(destination, capacity, source);
}

inline int strcpy_s(char *destination, size_t capacity, const char *source) {
    const size_t length = std::strlen(source);
    if (length >= capacity) return ERANGE;
    std::memcpy(destination, source, length + 1);
    return 0;
}

inline int wcstombs_s(size_t *converted, char *destination, size_t capacity, const wchar_t *source, size_t limit) {
    const size_t count = std::wcstombs(destination, source, limit < capacity ? limit : capacity);
    if (count == static_cast<size_t>(-1)) return EILSEQ;
    if (count >= capacity) return ERANGE;
    destination[count] = '\0';
    *converted = count + 1;
    return 0;
}

#endif
