#include "sip.h"

#include <algorithm>
#include <cctype>

namespace
{
std::string HeaderKey(std::string_view name)
{
    std::string key(name);
    for (char& c : key)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    // Compact SIP header names share the same index as their long forms.
    if (key.size() == 1)
    {
        switch (key.front())
        {
        case 'v': return "via";
        case 'f': return "from";
        case 't': return "to";
        case 'i': return "call-id";
        case 'm': return "contact";
        case 'l': return "content-length";
        case 'c': return "content-type";
        }
    }
    return key;
}

std::string_view Trim(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

size_t FindOutsideQuotes(std::string_view text, char delimiter)
{
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (quoted && text[i] == '\\') ++i;
        else if (text[i] == '"') quoted = !quoted;
        else if (!quoted && text[i] == delimiter) return i;
    }
    return text.npos;
}
} // namespace

SipParty ParseSipParty(std::string_view header)
{
    const auto open = FindOutsideQuotes(header, '<');
    std::string_view uri;
    if (open != header.npos)
    {
        const auto close = header.find('>', open + 1);
        if (close == header.npos) return {};
        uri = header.substr(open + 1, close - open - 1);
        header.remove_prefix(close + 1);
    }
    else
    {
        uri = header.substr(0, header.find(';'));
        header.remove_prefix(uri.size());
    }

    SipParty party{Trim(uri), {}};
    header = Trim(header);
    while (!header.empty())
    {
        if (header.front() != ';') return {};
        header.remove_prefix(1);
        const auto end = FindOutsideQuotes(header, ';');
        const auto parameter = header.substr(0, end);
        const auto equals = parameter.find('=');
        const auto name = Trim(parameter.substr(0, equals));
        if (name.size() == 3 && std::tolower(static_cast<unsigned char>(name[0])) == 't' &&
            std::tolower(static_cast<unsigned char>(name[1])) == 'a' &&
            std::tolower(static_cast<unsigned char>(name[2])) == 'g')
        {
            if (equals == parameter.npos || !party.tag.empty()) return {};
            party.tag = Trim(parameter.substr(equals + 1));
            if (party.tag.empty() || party.tag.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.!%*_+`'~") != party.tag.npos)
                return {};
        }
        header = end == header.npos ? std::string_view{} : header.substr(end);
    }
    return party;
}

void SipHeaders::build_index()
{
    index.clear();
    for (size_t i = 0; i < list.size(); ++i)
    {
        index[HeaderKey(list[i].name)].push_back(i);
    }
}

std::string SipHeaders::get_one(std::string_view name) const
{
    auto it = index.find(HeaderKey(name));
    if (it == index.end() || it->second.empty()) return "";
    return list[it->second.front()].value;
}

std::vector<std::string> SipHeaders::get_all(std::string_view name) const
{
    std::vector<std::string> values;
    auto it = index.find(HeaderKey(name));
    if (it == index.end()) return values;

    values.reserve(it->second.size());
    for (size_t idx : it->second)
    {
        if (idx < list.size()) values.push_back(list[idx].value);
    }
    return values;
}

void SipHeaders::add(std::string name, std::string value)
{
    size_t idx = list.size();
    std::string key = HeaderKey(name);
    list.push_back(SipHeader{std::move(name), std::move(value)});
    index[key].push_back(idx);
}
