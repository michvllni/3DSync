#include "xmlutil.h"

std::string stripXmlNamespaces(const std::string &xml)
{
    std::string out;
    out.reserve(xml.size());

    for (size_t i = 0; i < xml.size(); i++)
    {
        out += xml[i];
        if (xml[i] != '<')
            continue;

        size_t nameStart = i + 1;
        if (nameStart < xml.size() && xml[nameStart] == '/')
        {
            out += '/';
            nameStart++;
        }

        // A ':' before the end of the tag name means the token is prefixed.
        size_t scan = nameStart;
        size_t colon = std::string::npos;
        while (scan < xml.size() && xml[scan] != '>' && xml[scan] != ' ' &&
               xml[scan] != '\t' && xml[scan] != '\r' && xml[scan] != '\n' &&
               xml[scan] != '/')
        {
            if (xml[scan] == ':')
            {
                colon = scan;
                break;
            }
            scan++;
        }

        if (colon != std::string::npos)
            i = colon; // skip the prefix and the ':' itself
        else
            i = nameStart - 1;
    }
    return out;
}

std::string xmlTagText(const std::string &xml, const std::string &tag,
                                      size_t from, size_t to)
{
    std::string open = "<" + tag;
    size_t start = xml.find(open, from);
    if (start == std::string::npos || start >= to)
        return "";

    size_t gt = xml.find('>', start);
    if (gt == std::string::npos || gt >= to)
        return "";
    if (gt > start && xml[gt - 1] == '/')
        return ""; // self-closing, no text content

    size_t close = xml.find("</" + tag, gt);
    if (close == std::string::npos || close > to)
        return "";
    return xml.substr(gt + 1, close - gt - 1);
}

std::string normalizeEtag(std::string etag)
{
    if (etag.compare(0, 2, "W/") == 0)
        etag.erase(0, 2);
    if (etag.size() >= 2 && etag[0] == '"' && etag[etag.size() - 1] == '"')
        etag = etag.substr(1, etag.size() - 2);
    return etag;
}

std::string xmlUnescape(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++)
    {
        size_t semi;
        if (text[i] != '&' || (semi = text.find(';', i)) == std::string::npos || semi - i > 10)
        {
            out += text[i];
            continue;
        }
        std::string name = text.substr(i + 1, semi - i - 1);
        unsigned long code = 0;
        bool ok = true;
        if (name == "amp")
            code = '&';
        else if (name == "lt")
            code = '<';
        else if (name == "gt")
            code = '>';
        else if (name == "quot")
            code = '"';
        else if (name == "apos")
            code = '\'';
        else if (name.size() > 1 && name[0] == '#')
        {
            bool hex = name[1] == 'x' || name[1] == 'X';
            size_t from = hex ? 2 : 1;
            ok = from < name.size();
            for (size_t k = from; ok && k < name.size(); k++)
            {
                char c = name[k];
                int digit = (c >= '0' && c <= '9')               ? c - '0'
                            : hex && (c >= 'a' && c <= 'f') ? c - 'a' + 10
                            : hex && (c >= 'A' && c <= 'F') ? c - 'A' + 10
                                                            : -1;
                ok = digit >= 0;
                code = code * (hex ? 16 : 10) + (unsigned long)(digit < 0 ? 0 : digit);
                ok = ok && code <= 0x10FFFF;
            }
            // NUL and UTF-16 surrogates are not characters XML allows.
            ok = ok && code != 0 && !(code >= 0xD800 && code <= 0xDFFF);
        }
        else
            ok = false;
        if (!ok)
        {
            out += text[i];
            continue;
        }
        if (code < 0x80)
            out += (char)code;
        else if (code < 0x800)
        {
            out += (char)(0xC0 | (code >> 6));
            out += (char)(0x80 | (code & 0x3F));
        }
        else if (code < 0x10000)
        {
            out += (char)(0xE0 | (code >> 12));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        }
        else
        {
            out += (char)(0xF0 | (code >> 18));
            out += (char)(0x80 | ((code >> 12) & 0x3F));
            out += (char)(0x80 | ((code >> 6) & 0x3F));
            out += (char)(0x80 | (code & 0x3F));
        }
        i = semi;
    }
    return out;
}
