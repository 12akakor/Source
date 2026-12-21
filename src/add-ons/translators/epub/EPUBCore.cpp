/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Minimal EPUB reader: ZIP central directory + raw deflate via zlib,
 * container.xml/OPF navigation and XHTML-to-text conversion.
 */
#include "EPUBCore.h"
#include <string.h>
#include <map>
#include <string>
#include <vector>
#include <zlib.h>
namespace EPUBCore {
namespace {
const size_t kMaxEntries = 4096, kMaxEntrySize = 16 * 1024 * 1024;
const size_t kMaxTextSize = 16 * 1024 * 1024, kNoPosition = (size_t)-1;
const size_t kMaxStyleRuns = 65536, kMaxTocEntries = 1024;
uint16_t Read16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t Read32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
char Lower(char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
std::string LowerString(const std::string& value) {
	std::string result(value);
	for (size_t i = 0; i < result.size(); i++) result[i] = Lower(result[i]);
	return result;
}
bool EqualsIgnoreCase(const std::string& value, const char* expected) {
	size_t length = strlen(expected);
	if (value.size() != length) return false;
	for (size_t i = 0; i < length; i++)
		if (Lower(value[i]) != Lower(expected[i])) return false;
	return true;
}
std::string LocalName(const std::string& name) {
	size_t colon = name.find(':');
	return colon == std::string::npos ? name : name.substr(colon + 1);
}
void AppendUtf8(std::string& out, uint32_t cp) {
	if (cp <= 0x7f) { out += (char)cp; return; }
	int length = cp <= 0x7ff ? 2 : cp <= 0xffff ? 3 : 4; char buffer[4];
	for (int i = length - 1; i > 0; i--) { buffer[i] = (char)(0x80 | (cp & 0x3f)); cp >>= 6; }
	buffer[0] = (char)((length == 2 ? 0xc0 : length == 3 ? 0xe0 : 0xf0) | cp);
	out.append(buffer, length);
}
const char* const kNamedEntities[][2] = {
	{ "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" }, { "apos", "'" },
	{ "nbsp", " " }, { "mdash", "\xe2\x80\x94" }, { "ndash", "\xe2\x80\x93" },
	{ "hellip", "\xe2\x80\xa6" }, { "eacute", "\xc3\xa9" }
};
bool DecodeEntity(const std::string& name, std::string& out) {
	if (!name.empty() && name[0] == '#') {
		bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
		size_t i = hex ? 2 : 1, start = i;
		uint32_t cp = 0;
		for (; i < name.size(); i++) {
			char c = name[i]; uint32_t digit;
			if (c >= '0' && c <= '9') digit = c - '0';
			else if (hex && c >= 'a' && c <= 'f') digit = c - 'a' + 10;
			else if (hex && c >= 'A' && c <= 'F') digit = c - 'A' + 10;
			else return false;
			cp = cp * (hex ? 16 : 10) + digit;
			if (cp > 0x10ffff) return false;
		}
		if (i == start || cp == 0 || (cp >= 0xd800 && cp <= 0xdfff)) return false;
		AppendUtf8(out, cp); return true;
	}
	for (size_t i = 0; i < sizeof(kNamedEntities) / sizeof(kNamedEntities[0]); i++) {
		if (name == kNamedEntities[i][0]) { out += kNamedEntities[i][1]; return true; }
	}
	return false;
}
std::string DecodeEntities(const std::string& value) {
	std::string out;
	for (size_t i = 0; i < value.size();) {
		size_t semi = value[i] == '&' ? value.find(';', i + 1) : std::string::npos;
		if (semi != std::string::npos && semi - i <= 12
			&& DecodeEntity(value.substr(i + 1, semi - i - 1), out)) {
			i = semi + 1; continue;
		}
		out += value[i++];
	}
	return out;
}
bool GetAttr(const std::string& attrs, const char* wanted,
	std::string& value) {
	size_t i = 0, n = attrs.size();
	while (i < n) {
		while (i < n && IsSpace(attrs[i])) i++;
		size_t start = i;
		while (i < n && !IsSpace(attrs[i]) && attrs[i] != '=' && attrs[i] != '/')
			i++;
		std::string name = attrs.substr(start, i - start);
		while (i < n && IsSpace(attrs[i])) i++;
		if (i >= n || attrs[i] != '=') { i++; continue; }
		i++; while (i < n && IsSpace(attrs[i])) i++;
		char quote = i < n && (attrs[i] == '"' || attrs[i] == '\'') ? attrs[i++] : 0;
		start = i;
		while (i < n && (quote ? attrs[i] != quote : !IsSpace(attrs[i]))) i++;
		std::string raw = attrs.substr(start, i - start);
		if (quote && i < n) i++;
		if (EqualsIgnoreCase(LocalName(name), wanted)) { value = DecodeEntities(raw); return true; }
	}
	return false;
}
struct Tag {
	std::string name, attrs;
	bool closing, selfClosing;
};
// Returns the next element tag, skipping comments, CDATA and declarations.
bool NextTag(const std::string& text, size_t& pos, Tag& tag) {
	while (pos < text.size()) {
		size_t lt = text.find('<', pos);
		if (lt == std::string::npos) { pos = text.size(); return false; }
		if (text.compare(lt, 4, "<!--") == 0
			|| text.compare(lt, 9, "<![CDATA[") == 0) {
			size_t end = text.find(text[lt + 2] == '-' ? "-->" : "]]>", lt + 4);
			pos = end == std::string::npos ? text.size() : end + 3; continue;
		}
		if (lt + 1 >= text.size()) { pos = text.size(); return false; }
		if (text[lt + 1] == '?' || text[lt + 1] == '!') {
			size_t end = text.find('>', lt + 2);
			pos = end == std::string::npos ? text.size() : end + 1; continue;
		}
		size_t i = lt + 1; tag.closing = text[i] == '/';
		if (tag.closing) i++;
		size_t nameStart = i;
		while (i < text.size() && !IsSpace(text[i]) && text[i] != '>'
			&& text[i] != '/') i++;
		if (i == nameStart) { pos = lt + 1; continue; }
		tag.name.clear();
		for (size_t k = nameStart; k < i; k++) tag.name += Lower(text[k]);
		size_t attrStart = i; char quote = 0;
		for (; i < text.size(); i++) {
			char c = text[i];
			if (quote) { if (c == quote) quote = 0; }
			else if (c == '"' || c == '\'') quote = c;
			else if (c == '>') break;
		}
		if (i >= text.size()) { pos = text.size(); return false; }
		tag.attrs = text.substr(attrStart, i - attrStart);
		size_t end = tag.attrs.size();
		while (end > 0 && IsSpace(tag.attrs[end - 1])) end--;
		tag.selfClosing = end > 0 && tag.attrs[end - 1] == '/';
		if (tag.selfClosing) end--;
		while (end > 0 && IsSpace(tag.attrs[end - 1])) end--;
		tag.attrs.resize(end); pos = i + 1; return true;
	}
	return false;
}
struct ZipEntry {
	std::string name;
	uint16_t flags, method;
	uint32_t crc, compressedSize, uncompressedSize, localOffset;
};
bool Inflate(const uint8_t* source, size_t sourceSize, size_t expectedSize,
	std::string& out) {
	z_stream stream;
	memset(&stream, 0, sizeof(stream));
	if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return false;
	stream.next_in = (Bytef*)source; stream.avail_in = (uInt)sourceSize;
	char buffer[16384]; int result;
	do {
		stream.next_out = (Bytef*)buffer;
		stream.avail_out = sizeof(buffer);
		result = inflate(&stream, Z_NO_FLUSH);
		size_t produced = sizeof(buffer) - stream.avail_out;
		if ((result != Z_OK && result != Z_STREAM_END) || out.size() + produced > kMaxEntrySize) {
			inflateEnd(&stream); return false;
		}
		out.append(buffer, produced);
	} while (result != Z_STREAM_END);
	inflateEnd(&stream);
	return expectedSize == 0 || out.size() == expectedSize;
}
struct Zip {
	Zip() : fData(NULL), fSize(0) {}
	bool Open(const uint8_t* data, size_t size);
	bool Read(const std::string& name, std::string& out) const;
	bool ReadEntry(const ZipEntry& entry, std::string& out) const;
	const uint8_t* fData; size_t fSize; std::vector<ZipEntry> fEntries;
};
bool Zip::Open(const uint8_t* data, size_t size) {
	fData = data; fSize = size; fEntries.clear();
	if (size < 22) return false;
	size_t minimum = size > 65557 ? size - 65557 : 0, eocd = kNoPosition;
	for (size_t i = size - 22;; i--) {
		if (Read32(data + i) == 0x06054b50) { eocd = i; break; }
		if (i == minimum) break;
	}
	if (eocd == kNoPosition) return false;
	uint16_t disk = Read16(data + eocd + 4), cdDisk = Read16(data + eocd + 6);
	uint16_t onDisk = Read16(data + eocd + 8), total = Read16(data + eocd + 10);
	uint32_t cdSize = Read32(data + eocd + 12), cdOffset = Read32(data + eocd + 16);
	// ZIP64 and multi-disk archives are not supported.
	if (disk || cdDisk || onDisk != total || total == 0xffff
		|| cdOffset == 0xffffffff || cdSize == 0xffffffff
		|| total > kMaxEntries || (uint64_t)cdOffset + cdSize > size)
		return false;
	size_t pos = cdOffset;
	for (uint32_t n = 0; n < total; n++) {
		if (pos + 46 > size || Read32(data + pos) != 0x02014b50) return false;
		ZipEntry e;
		e.flags = Read16(data + pos + 8); e.method = Read16(data + pos + 10);
		e.crc = Read32(data + pos + 16);
		e.compressedSize = Read32(data + pos + 20);
		e.uncompressedSize = Read32(data + pos + 24);
		e.localOffset = Read32(data + pos + 42);
		uint16_t nl = Read16(data + pos + 28), xl = Read16(data + pos + 30);
		uint16_t cl = Read16(data + pos + 32);
		if (pos + 46 + nl + xl + cl > size) return false;
		e.name.assign((const char*)data + pos + 46, nl);
		fEntries.push_back(e); pos += 46 + nl + xl + cl;
	}
	return true;
}
bool Zip::Read(const std::string& name, std::string& out) const {
	for (size_t i = 0; i < fEntries.size(); i++)
		if (fEntries[i].name == name) return ReadEntry(fEntries[i], out);
	return false;
}
bool Zip::ReadEntry(const ZipEntry& entry, std::string& out) const {
	out.clear();
	if ((entry.flags & 1) != 0 || entry.compressedSize > kMaxEntrySize
		|| entry.uncompressedSize > kMaxEntrySize
		|| entry.localOffset > fSize || fSize - entry.localOffset < 30)
		return false;
	const uint8_t* local = fData + entry.localOffset;
	if (Read32(local) != 0x04034b50) return false;
	uint64_t dataStart = (uint64_t)entry.localOffset + 30
		+ Read16(local + 26) + Read16(local + 28);
	if (dataStart + entry.compressedSize > fSize) return false;
	const uint8_t* source = fData + dataStart;
	if (entry.method == 0) {
		if (entry.compressedSize != entry.uncompressedSize) return false;
		out.assign((const char*)source, entry.compressedSize);
	} else if (entry.method == 8) {
		if (!Inflate(source, entry.compressedSize, entry.uncompressedSize,
				out)) return false;
	} else return false;
	return crc32(0L, (const Bytef*)out.data(), (uInt)out.size()) == entry.crc;
}
int HexValue(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}
std::string PercentDecode(const std::string& value) {
	std::string out;
	for (size_t i = 0; i < value.size(); i++) {
		if (value[i] == '%' && i + 2 < value.size()) {
			int high = HexValue(value[i + 1]), low = HexValue(value[i + 2]);
			if (high >= 0 && low >= 0) { out += (char)((high << 4) | low); i += 2; continue; }
		}
		out += value[i];
	}
	return out;
}
std::string ResolvePath(const std::string& baseDir, const std::string& href) {
	std::string path = href;
	size_t cut = path.find_first_of("#?");
	if (cut != std::string::npos) path.erase(cut);
	path = PercentDecode(path);
	for (size_t i = 0; i < path.size(); i++)
		if (path[i] == '\\') path[i] = '/';
	std::string combined = (!path.empty() && path[0] == '/')
		? path.substr(1) : (baseDir.empty() ? path : baseDir + "/" + path);
	std::vector<std::string> parts;
	size_t start = 0;
	while (start <= combined.size()) {
		size_t slash = combined.find('/', start);
		std::string part = combined.substr(start,
			slash == std::string::npos ? std::string::npos : slash - start);
		if (part == "..") { if (!parts.empty()) parts.pop_back(); }
		else if (!part.empty() && part != ".") parts.push_back(part);
		if (slash == std::string::npos) break;
		start = slash + 1;
	}
	std::string result;
	for (size_t i = 0; i < parts.size(); i++) {
		if (i > 0) result += '/';
		result += parts[i];
	}
	return result;
}
void PushStyle(std::vector<StyleRun>& runs, const StyleRun& run) {
	if (!runs.empty() && runs.back().flags == run.flags
		&& runs.back().heading == run.heading)
		return;
	runs.push_back(run);
}
void AppendRuns(std::vector<StyleRun>& out, const std::vector<StyleRun>& in,
	size_t shift) {
	for (size_t i = 0; i < in.size(); i++) {
		StyleRun run = in[i]; run.offset += shift; PushStyle(out, run);
	}
}
class TextBuilder {
public:
	TextBuilder(std::vector<StyleRun>* styles)
		: fBreaks(0), fSpace(false), fPre(false), fFlags(0), fHeading(0),
			fStyles(styles) {}
	void SetStyle(uint8_t flags, uint8_t heading) { fFlags = flags; fHeading = heading; }
	void SetPre(bool pre) { fPre = pre; }
	void RequestBreak(int count) {
		if (count > fBreaks) fBreaks = count;
		fSpace = false;
	}
	void RequestSpace() { if (fBreaks == 0) fSpace = true; }
	void TrimEnd() {
		while (!fOut.empty() && (fOut[fOut.size() - 1] == ' '
				|| fOut[fOut.size() - 1] == '\t')) {
			fOut.erase(fOut.size() - 1);
			if (fStyles != NULL)
				while (!fStyles->empty()
					&& fStyles->back().offset >= fOut.size())
					fStyles->pop_back();
		}
	}
	void Put(char c) {
		if (fStyles != NULL && fStyles->size() < kMaxStyleRuns
			&& (fStyles->empty() || fStyles->back().flags != fFlags
				|| fStyles->back().heading != fHeading)) {
			StyleRun run; run.offset = fOut.size(); run.flags = fFlags;
			run.heading = fHeading; fStyles->push_back(run);
		}
		fOut += c;
	}
	void FlushPending() {
		if (fBreaks > 0) {
			TrimEnd();
			size_t existing = 0;
			for (size_t i = fOut.size(); i > 0 && fOut[i - 1] == '\n'; i--)
				existing++;
			while (!fOut.empty() && existing < (size_t)fBreaks && existing < 2)
				Put('\n'), existing++;
			fBreaks = 0; fSpace = false;
		}
		if (fSpace && !fOut.empty()) {
			char last = fOut[fOut.size() - 1];
			if (last != '\n' && last != ' ' && last != '\t') Put(' ');
		}
		fSpace = false;
	}
	void AppendChar(char c) {
		if (!fPre && IsSpace(c)) { RequestSpace(); return; }
		FlushPending(); Put(c);
	}
	void AppendLiteral(const std::string& text) {
		if (fPre) { FlushPending(); for (size_t i = 0; i < text.size(); i++) Put(text[i]); }
		else for (size_t i = 0; i < text.size(); i++) AppendChar(text[i]);
	}
	const std::string& Output() const { return fOut; }
private:
	int fBreaks; bool fSpace, fPre; uint8_t fFlags, fHeading;
	std::vector<StyleRun>* fStyles; std::string fOut;
};
void AppendText(TextBuilder& builder, const std::string& raw) {
	for (size_t i = 0; i < raw.size();) {
		char c = raw[i];
		if (c == '&') {
			size_t semi = raw.find(';', i + 1); std::string decoded;
			if (semi != std::string::npos && semi - i <= 12
				&& DecodeEntity(raw.substr(i + 1, semi - i - 1), decoded)) {
				builder.AppendLiteral(decoded); i = semi + 1; continue;
			}
		}
		if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') {
			i++; continue;
		}
		builder.AppendChar(c == '\r' ? '\n' : c); i++;
	}
}
bool IsBlockTag(const std::string& name) {
	static const char* kBlocks[] = { "p", "div", "h1", "h2", "h3", "h4",
		"h5", "h6", "li", "ul", "ol", "dl", "dt", "dd", "blockquote", "pre",
		"table", "tr", "section", "article", "header", "footer", "nav",
		"aside", "figure", "figcaption", "form", "fieldset", "address",
		"center", "hr", "body", "html" };
	for (size_t i = 0; i < sizeof(kBlocks) / sizeof(kBlocks[0]); i++)
		if (name == kBlocks[i]) return true;
	return false;
}
void HtmlToText(const std::string& html, std::string& out,
	std::vector<StyleRun>* styles) {
	TextBuilder builder(styles); int skip = 0, bold = 0, italic = 0;
	int underline = 0, strike = 0, mono = 0; uint8_t heading = 0;
	std::string skipName; size_t pos = 0; Tag tag;
	while (pos < html.size()) {
		size_t lt = html.find('<', pos);
		if (lt == std::string::npos) {
			if (skip == 0) AppendText(builder, html.substr(pos));
			break;
		}
		if (lt > pos && skip == 0)
			AppendText(builder, html.substr(pos, lt - pos));
		pos = lt; size_t tagPos = pos;
		if (!NextTag(html, tagPos, tag)) break;
		pos = tagPos; std::string name = LocalName(tag.name);
		if (skip > 0) {
			if (name == skipName) {
				if (tag.closing) skip--;
				else if (!tag.selfClosing) skip++;
			} else if (name == "body" && !tag.closing && skipName == "head")
				skip = 0, skipName.clear();
			continue;
		}
		bool opening = !tag.closing && !tag.selfClosing;
		if (opening && (name == "head" || name == "script"
				|| name == "style" || name == "svg")) {
			skip = 1; skipName = name; continue;
		}
		if (name == "pre") {
			if (tag.closing) {
				if (mono > 0) mono--;
				builder.SetPre(false); builder.RequestBreak(2);
			} else if (!tag.selfClosing) {
				mono++; builder.RequestBreak(2); builder.SetPre(true);
			}
		} else if (name == "br") builder.RequestBreak(1);
		else if (name == "td" || name == "th") builder.RequestSpace();
		else if (IsBlockTag(name)) builder.RequestBreak(2);
		if (tag.closing || opening) {
			int delta = tag.closing ? -1 : 1;
			if (name == "b" || name == "strong") bold += delta;
			else if (name == "i" || name == "em") italic += delta;
			else if (name == "u" || name == "ins") underline += delta;
			else if (name == "s" || name == "strike" || name == "del") strike += delta;
			else if (name == "code" || name == "tt" || name == "kbd"
				|| name == "samp") mono += delta;
			else if (name.size() == 2 && name[0] == 'h'
				&& name[1] >= '1' && name[1] <= '6') {
				if (tag.closing) heading = 0;
				else heading = (uint8_t)(name[1] - '0');
			}
			if (bold < 0) bold = 0; if (italic < 0) italic = 0;
			if (underline < 0) underline = 0; if (strike < 0) strike = 0;
			if (mono < 0) mono = 0;
			uint8_t flags = 0;
			if (bold > 0) flags |= STYLE_BOLD;
			if (italic > 0) flags |= STYLE_ITALIC;
			if (underline > 0) flags |= STYLE_UNDERLINE;
			if (strike > 0) flags |= STYLE_STRIKEOUT;
			if (mono > 0) flags |= STYLE_MONO;
			builder.SetStyle(flags, heading);
		}
	}
	builder.RequestBreak(2); builder.FlushPending();
	out = builder.Output();
	size_t start = 0, end = out.size();
	while (start < end && IsSpace(out[start])) start++;
	while (end > start && IsSpace(out[end - 1])) end--;
	out = out.substr(start, end - start);
	if (styles != NULL) {
		std::vector<StyleRun> adjusted;
		for (size_t i = 0; i < styles->size(); i++) {
			StyleRun run = (*styles)[i];
			if (run.offset >= end) continue;
			run.offset = run.offset > start ? run.offset - start : 0;
			PushStyle(adjusted, run);
		}
		styles->swap(adjusted);
	}
}
struct ManifestItem {
	std::string id, href, mediaType, properties;
};
bool IsXHTML(const std::string& mediaType) {
	std::string type = LowerString(mediaType);
	return type == "application/xhtml+xml" || type == "text/html"
		|| type == "application/xml" || type == "text/xml";
}
std::string DirectoryOf(const std::string& path) {
	size_t slash = path.find_last_of('/');
	return slash == std::string::npos ? std::string() : path.substr(0, slash);
}
bool HasToken(const std::string& value, const char* token) {
	size_t i = 0;
	while (i < value.size()) {
		while (i < value.size() && IsSpace(value[i])) i++;
		size_t start = i;
		while (i < value.size() && !IsSpace(value[i])) i++;
		if (i > start && EqualsIgnoreCase(value.substr(start, i - start), token))
			return true;
	}
	return false;
}
std::string NormalizeLabel(const std::string& raw) {
	std::string decoded = DecodeEntities(raw), out;
	for (size_t i = 0; i < decoded.size(); i++) {
		char c = decoded[i];
		if (IsSpace(c)) {
			if (!out.empty() && out[out.size() - 1] != ' ') out += ' ';
		} else out += c;
	}
	if (!out.empty() && out[out.size() - 1] == ' ') out.erase(out.size() - 1);
	return out;
}
std::string ReadTextUntilClose(const std::string& html, size_t& pos,
	const std::string& name) {
	std::string raw; Tag tag;
	while (pos < html.size()) {
		size_t before = pos, lt = html.find('<', pos);
		if (lt == std::string::npos) {
			raw.append(html, before, std::string::npos);
			pos = html.size(); break;
		}
		raw.append(html, before, lt - before); pos = lt;
		if (!NextTag(html, pos, tag)) break;
		if (tag.closing && LocalName(tag.name) == name) break;
	}
	return NormalizeLabel(raw);
}
struct TocEntry {
	std::string title, path;
};
void ParseNav(const std::string& html, const std::string& navPath,
	std::vector<TocEntry>& toc) {
	size_t pos = 0; Tag tag; bool inToc = false; int depth = 0;
	std::string base = DirectoryOf(navPath);
	while (NextTag(html, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (name == "nav") {
			if (!tag.closing && !tag.selfClosing) {
				std::string type;
				if (!inToc && GetAttr(tag.attrs, "type", type)
					&& EqualsIgnoreCase(type, "toc")) {
					inToc = true; depth = 1;
				} else if (inToc) depth++;
			} else if (tag.closing && inToc) {
				if (--depth == 0) break;
			}
		} else if (inToc && name == "a" && !tag.closing && !tag.selfClosing) {
			std::string href;
			if (GetAttr(tag.attrs, "href", href)) {
				std::string title = ReadTextUntilClose(html, pos, "a");
				if (!title.empty() && toc.size() < kMaxTocEntries) {
					TocEntry entry; entry.title = title;
					entry.path = ResolvePath(base, href); toc.push_back(entry);
				}
			}
		}
	}
}
void ParseNCX(const std::string& xml, const std::string& ncxPath,
	std::vector<TocEntry>& toc) {
	size_t pos = 0; Tag tag; std::string title, base = DirectoryOf(ncxPath);
	bool inMap = false;
	while (NextTag(xml, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (name == "navmap") {
			inMap = !tag.closing && !tag.selfClosing;
			continue;
		}
		if (!inMap || tag.closing) continue;
		if (name == "text" && !tag.selfClosing)
			title = ReadTextUntilClose(xml, pos, "text");
		else if (name == "content") {
			std::string src;
			if (!title.empty() && GetAttr(tag.attrs, "src", src)
				&& toc.size() < kMaxTocEntries) {
				TocEntry entry; entry.title = title;
				entry.path = ResolvePath(base, src); toc.push_back(entry);
				title.clear();
			}
		}
	}
}
bool StartsWithIgnoreCase(const std::string& text, const std::string& prefix) {
	if (prefix.empty() || text.size() < prefix.size()) return false;
	for (size_t i = 0; i < prefix.size(); i++)
		if (Lower(text[i]) != Lower(prefix[i])) return false;
	return true;
}
bool ParseOPF(const std::string& opf, const std::string& opfPath,
	const Zip& zip, std::string& text, std::vector<StyleRun>* styles) {
	std::vector<ManifestItem> manifest; std::map<std::string, size_t> byId;
	std::vector<std::string> spine; std::string spineToc;
	size_t pos = 0; Tag tag;
	while (NextTag(opf, pos, tag)) {
		if (tag.closing) continue;
		std::string name = LocalName(tag.name);
		if (name == "item") {
			ManifestItem item;
			GetAttr(tag.attrs, "id", item.id);
			GetAttr(tag.attrs, "href", item.href);
			GetAttr(tag.attrs, "media-type", item.mediaType);
			GetAttr(tag.attrs, "properties", item.properties);
			if (!item.id.empty() && !item.href.empty()) {
				byId[item.id] = manifest.size(); manifest.push_back(item);
			}
		} else if (name == "itemref") {
			std::string idref;
			if (GetAttr(tag.attrs, "idref", idref)) spine.push_back(idref);
		} else if (name == "spine") GetAttr(tag.attrs, "toc", spineToc);
	}
	std::vector<size_t> documents;
	for (size_t i = 0; i < spine.size(); i++) {
		std::map<std::string, size_t>::const_iterator it = byId.find(spine[i]);
		if (it != byId.end() && IsXHTML(manifest[it->second].mediaType))
			documents.push_back(it->second);
	}
	if (documents.empty()) for (size_t i = 0; i < manifest.size(); i++)
		if (IsXHTML(manifest[i].mediaType)) documents.push_back(i);
	std::string baseDir = DirectoryOf(opfPath);
	std::vector<TocEntry> toc;
	for (size_t i = 0; i < manifest.size() && toc.empty(); i++) {
		if (!HasToken(manifest[i].properties, "nav")) continue;
		std::string path = ResolvePath(baseDir, manifest[i].href), nav;
		if (!zip.Read(path, nav)) continue;
		if (nav.size() >= 3 && (uint8_t)nav[0] == 0xef
			&& (uint8_t)nav[1] == 0xbb && (uint8_t)nav[2] == 0xbf)
			nav.erase(0, 3);
		ParseNav(nav, path, toc);
	}
	if (toc.empty()) {
		size_t ncxIndex = manifest.size();
		std::map<std::string, size_t>::const_iterator it = byId.find(spineToc);
		if (!spineToc.empty() && it != byId.end()) ncxIndex = it->second;
		else for (size_t i = 0; i < manifest.size(); i++)
			if (EqualsIgnoreCase(manifest[i].mediaType,
					"application/x-dtbncx+xml")) { ncxIndex = i; break; }
		if (ncxIndex < manifest.size()) {
			std::string path = ResolvePath(baseDir, manifest[ncxIndex].href), ncx;
			if (zip.Read(path, ncx)) {
				if (ncx.size() >= 3 && (uint8_t)ncx[0] == 0xef
					&& (uint8_t)ncx[1] == 0xbb && (uint8_t)ncx[2] == 0xbf)
					ncx.erase(0, 3);
				ParseNCX(ncx, path, toc);
			}
		}
	}
	std::map<std::string, std::string> chapterTitles;
	for (size_t i = 0; i < toc.size(); i++)
		if (chapterTitles.find(toc[i].path) == chapterTitles.end())
			chapterTitles[toc[i].path] = toc[i].title;
	std::string result; std::vector<StyleRun> resultStyles;
	if (toc.size() > 1) {
		result = "Contents\n\n";
		if (styles != NULL) {
			StyleRun headingRun; headingRun.offset = 0; headingRun.flags = 0;
			headingRun.heading = 1; resultStyles.push_back(headingRun);
			StyleRun bodyRun; bodyRun.offset = result.size(); bodyRun.flags = 0;
			bodyRun.heading = 0; resultStyles.push_back(bodyRun);
		}
		bool first = true;
		for (size_t i = 0; i < toc.size(); i++) {
			if (toc[i].title.empty()) continue;
			if (!first) result += '\n';
			if (result.size() + toc[i].title.size() > kMaxTextSize) return false;
			result += toc[i].title; first = false;
		}
	}
	size_t read = 0;
	for (size_t i = 0; i < documents.size(); i++) {
		std::string document, chapter; std::vector<StyleRun> chapterStyles;
		std::string path = ResolvePath(baseDir, manifest[documents[i]].href);
		if (!zip.Read(path, document)) continue;
		read++;
		if (document.size() >= 3 && (uint8_t)document[0] == 0xef
			&& (uint8_t)document[1] == 0xbb && (uint8_t)document[2] == 0xbf)
			document.erase(0, 3);
		HtmlToText(document, chapter, styles != NULL ? &chapterStyles : NULL);
		if (chapter.empty()) continue;
		std::map<std::string, std::string>::const_iterator titleIt
			= chapterTitles.find(path);
		if (titleIt != chapterTitles.end()
			&& !StartsWithIgnoreCase(chapter, titleIt->second)) {
			std::string combined = titleIt->second + "\n\n" + chapter;
			if (styles != NULL) {
				std::vector<StyleRun> combinedStyles;
				StyleRun headingRun; headingRun.offset = 0; headingRun.flags = 0;
				headingRun.heading = 1; PushStyle(combinedStyles, headingRun);
				AppendRuns(combinedStyles, chapterStyles,
					titleIt->second.size() + 2);
				chapterStyles.swap(combinedStyles);
			}
			chapter.swap(combined);
		}
		size_t separator = result.empty() ? 0 : 2;
		if (result.size() + separator + chapter.size() > kMaxTextSize)
			return false;
		if (styles != NULL) {
			size_t chapterStart = result.size() + separator;
			if (separator > 0 && !resultStyles.empty()
				&& (resultStyles.back().flags != 0
					|| resultStyles.back().heading != 0)) {
				StyleRun bodyRun; bodyRun.offset = result.size();
				bodyRun.flags = 0; bodyRun.heading = 0;
				PushStyle(resultStyles, bodyRun);
			}
			AppendRuns(resultStyles, chapterStyles, chapterStart);
		}
		if (separator > 0) result += "\n\n";
		result += chapter;
	}
	if (read == 0) return false;
	if (!result.empty()) result += '\n';
	text = result;
	if (styles != NULL) styles->swap(resultStyles);
	return true;
}
}	// namespace
bool IsEPUB(const uint8_t* data, size_t size) {
	if (data == NULL || size < 4 || data[0] != 'P' || data[1] != 'K'
		|| data[2] != 3 || data[3] != 4)
		return false;
	Zip zip;
	if (!zip.Open(data, size)) return false;
	for (size_t i = 0; i < zip.fEntries.size(); i++) {
		const ZipEntry& entry = zip.fEntries[i];
		if (entry.name != "mimetype") continue;
		std::string mimetype;
		if (entry.method != 0 || !zip.ReadEntry(entry, mimetype))
			return false;
		while (!mimetype.empty() && IsSpace(mimetype[mimetype.size() - 1]))
			mimetype.erase(mimetype.size() - 1);
		return mimetype == "application/epub+zip";
	}
	return false;
}
bool ExtractText(const uint8_t* data, size_t size, std::string& text,
	std::vector<StyleRun>* styles) {
	text.clear();
	if (styles != NULL) styles->clear();
	if (data == NULL || size == 0) return false;
	Zip zip;
	if (!zip.Open(data, size)) return false;
	std::string opfPath, container, opf;
	if (zip.Read("META-INF/container.xml", container)) {
		size_t pos = 0; Tag tag;
		while (NextTag(container, pos, tag)) {
			if (!tag.closing && LocalName(tag.name) == "rootfile"
				&& GetAttr(tag.attrs, "full-path", opfPath)
				&& !opfPath.empty())
				break;
		}
	}
	if (!opfPath.empty()) opfPath = ResolvePath("", opfPath);
	if (opfPath.empty()) {
		for (size_t i = 0; i < zip.fEntries.size(); i++) {
			std::string lower = LowerString(zip.fEntries[i].name);
			if (lower.size() > 4 && lower.substr(lower.size() - 4) == ".opf") {
				opfPath = zip.fEntries[i].name; break;
			}
		}
	}
	if (opfPath.empty() || !zip.Read(opfPath, opf)) return false;
	return ParseOPF(opf, opfPath, zip, text, styles);
}
}	// namespace EPUBCore
