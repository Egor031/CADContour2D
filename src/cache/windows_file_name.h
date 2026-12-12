#pragma once

#include <QDir>
#include <QString>
#include <QStringView>

#include <string>

namespace cadcontour::cache::file {

// Convert a normalized absolute path for Win32 file APIs, including long and UNC paths.
inline std::wstring nativeWindowsPath(const QString &absolutePath)
{
    const auto native = QDir::toNativeSeparators(absolutePath).toStdWString();
    if (native.starts_with(LR"(\\?\)") || native.starts_with(LR"(\\.\)")) return native;
    if (native.starts_with(LR"(\\)")) return LR"(\\?\UNC\)" + native.substr(2);
    return LR"(\\?\)" + native;
}

// For a single portable Windows file or directory name. Empty means valid.
inline QString windowsFileNameError(QStringView name)
{
    const auto ambiguous = QStringLiteral("Empty, ambiguous or reserved path component");
    if (name.isEmpty() || name.endsWith(u'.') || name.endsWith(u' ') || name.size() > 255)
        return ambiguous;

    const auto dot = name.indexOf(u'.');
    const auto stem = name.first(dot < 0 ? name.size() : dot).trimmed().toString().toUpper();
    if (stem == u"CON" || stem == u"PRN" || stem == u"AUX" || stem == u"NUL"
        || stem == u"CONIN$" || stem == u"CONOUT$") return ambiguous;
    if (stem.size() == 4 && (stem.startsWith(u"COM") || stem.startsWith(u"LPT"))
        && QStringView(u"123456789\u00b9\u00b2\u00b3").contains(stem[3])) return ambiguous;

    for (qsizetype i = 0; i < name.size(); ++i) {
        const auto c = name[i];
        if (c.unicode() < 32 || QStringView(u"<>:\"/\\|?*").contains(c))
            return QStringLiteral("Invalid Windows filename character");
        if (c.isHighSurrogate()) {
            if (++i >= name.size() || !name[i].isLowSurrogate())
                return QStringLiteral("Invalid Unicode path");
        } else if (c.isLowSurrogate()) return QStringLiteral("Invalid Unicode path");
    }
    return {};
}

} // namespace cadcontour::cache::file
