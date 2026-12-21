/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Minimal EPUB reader: ZIP central directory + raw deflate via zlib,
 * container.xml/OPF navigation and XHTML-to-text conversion.
 */
#include "EPUBCore.h"
#include "HTMLEntities.h"
#include <stdio.h>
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
uint32_t Windows1252Codepoint(uint8_t byte) {
	static const uint16_t kTable[32] = {
		0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
		0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
		0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
		0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178
	};
	return byte >= 0x80 && byte <= 0x9f ? kTable[byte - 0x80] : byte;
}
void DecodeWindows1252(const std::string& raw, std::string& out) {
	out.clear();
	out.reserve(raw.size() * 3 / 2);
	for (size_t i = 0; i < raw.size(); i++)
		AppendUtf8(out, Windows1252Codepoint((uint8_t)raw[i]));
}
bool IsValidUtf8(const std::string& text) {
	for (size_t i = 0; i < text.size();) {
		uint8_t b = (uint8_t)text[i];
		if (b < 0x80) { i++; continue; }
		size_t length;
		uint32_t cp;
		if (b >= 0xc2 && b <= 0xdf) { length = 2; cp = b & 0x1f; }
		else if (b >= 0xe0 && b <= 0xef) { length = 3; cp = b & 0x0f; }
		else if (b >= 0xf0 && b <= 0xf4) { length = 4; cp = b & 0x07; }
		else return false;
		if (i + length > text.size()) return false;
		for (size_t k = 1; k < length; k++) {
			uint8_t c = (uint8_t)text[i + k];
			if ((c & 0xc0) != 0x80) return false;
			cp = (cp << 6) | (c & 0x3f);
		}
		if ((length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000)
			|| cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
			return false;
		i += length;
	}
	return true;
}
std::string DeclaredEncoding(const std::string& raw) {
	size_t limit = raw.size() < 512 ? raw.size() : 512;
	std::string head = LowerString(raw.substr(0, limit));
	size_t pos = head.find("encoding");
	if (pos == std::string::npos) return std::string();
	pos = head.find('=', pos + 8);
	if (pos == std::string::npos) return std::string();
	pos++;
	while (pos < head.size() && IsSpace(head[pos])) pos++;
	if (pos >= head.size()) return std::string();
	char quote = head[pos];
	if (quote != '"' && quote != '\'') return std::string();
	size_t end = head.find(quote, pos + 1);
	if (end == std::string::npos) return std::string();
	return head.substr(pos + 1, end - pos - 1);
}
bool DecodeText(const std::string& raw, std::string& out) {
	size_t i = 0; bool le = false, be = false;
	if (raw.size() >= 3 && (uint8_t)raw[0] == 0xef
		&& (uint8_t)raw[1] == 0xbb && (uint8_t)raw[2] == 0xbf) {
		out = raw.substr(3); return true;
	}
	if (raw.size() >= 2 && (uint8_t)raw[0] == 0xff && (uint8_t)raw[1] == 0xfe) {
		le = true; i = 2;
	} else if (raw.size() >= 2 && (uint8_t)raw[0] == 0xfe
		&& (uint8_t)raw[1] == 0xff) {
		be = true; i = 2;
	} else if (raw.size() >= 4 && raw[0] == '<' && raw[1] == '\0'
		&& raw[2] == '?' && raw[3] == '\0') {
		le = true;
	} else if (raw.size() >= 4 && raw[0] == '\0' && raw[1] == '<'
		&& raw[2] == '\0' && raw[3] == '?') {
		be = true;
	}
	if (!le && !be) {
		std::string encoding = DeclaredEncoding(raw);
		if (encoding == "windows-1252" || encoding == "cp1252"
			|| encoding == "iso-8859-1" || encoding == "latin1"
			|| encoding == "latin-1" || !IsValidUtf8(raw)) {
			DecodeWindows1252(raw, out);
			return true;
		}
		out = raw; return true;
	}
	if ((raw.size() - i) % 2 != 0) return false;
	out.clear(); out.reserve((raw.size() - i) / 2);
	for (; i + 1 < raw.size(); i += 2) {
		uint32_t cp = le ? ((uint8_t)raw[i] | ((uint32_t)(uint8_t)raw[i + 1] << 8))
			: (((uint32_t)(uint8_t)raw[i] << 8) | (uint8_t)raw[i + 1]);
		if (cp >= 0xd800 && cp <= 0xdbff) {
			if (i + 3 >= raw.size()) return false;
			uint32_t low = le
				? ((uint8_t)raw[i + 2] | ((uint32_t)(uint8_t)raw[i + 3] << 8))
				: (((uint32_t)(uint8_t)raw[i + 2] << 8) | (uint8_t)raw[i + 3]);
			if (low < 0xdc00 || low > 0xdfff) return false;
			cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
			i += 2;
		} else if (cp >= 0xdc00 && cp <= 0xdfff) return false;
		AppendUtf8(out, cp);
	}
	return true;
}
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
		if (cp >= 0x80 && cp <= 0x9f)
			cp = Windows1252Codepoint((uint8_t)cp);
		AppendUtf8(out, cp); return true;
	}
	size_t low = 0, high = sizeof(kHTMLEntities) / sizeof(kHTMLEntities[0]);
	while (low < high) {
		size_t mid = low + (high - low) / 2;
		int cmp = name.compare(kHTMLEntities[mid].name);
		if (cmp == 0) { out += kHTMLEntities[mid].value; return true; }
		if (cmp < 0) high = mid; else low = mid + 1;
	}
	return false;
}
size_t FindEntitySemicolon(const std::string& value, size_t amp) {
	size_t limit = amp + 33 < value.size() ? amp + 33 : value.size();
	for (size_t i = amp + 1; i < limit; i++)
		if (value[i] == ';') return i;
	return std::string::npos;
}
std::string DecodeEntities(const std::string& value) {
	std::string out;
	for (size_t i = 0; i < value.size();) {
		size_t semi = value[i] == '&'
			? FindEntitySemicolon(value, i) : std::string::npos;
		if (semi != std::string::npos && semi - i <= 32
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
	size_t start;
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
		tag.start = lt;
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
	bool ReadText(const std::string& name, std::string& out) const {
		std::string raw;
		return Read(name, raw) && DecodeText(raw, out);
	}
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
	void SetPrefix(const std::string& prefix) { fPrefix = prefix; }
	void ClearPrefix() { fPrefix.clear(); }
	void RequestBreak(int count) {
		if (!fPrefix.empty() && count > 1) count = 1;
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
		if (!fPrefix.empty()) {
			std::string prefix; prefix.swap(fPrefix);
			for (size_t i = 0; i < prefix.size(); i++) Put(prefix[i]);
		}
	}
	void AppendChar(char c) {
		if (!fPre && IsSpace(c)) { RequestSpace(); return; }
		FlushPending(); Put(c);
	}
	void AppendLiteral(const std::string& text) {
		if (fPre) { FlushPending(); for (size_t i = 0; i < text.size(); i++) Put(text[i]); }
		else for (size_t i = 0; i < text.size(); i++) AppendChar(text[i]);
	}
	void AppendRaw(const std::string& text) {
		FlushPending();
		for (size_t i = 0; i < text.size(); i++) Put(text[i]);
	}
	const std::string& Output() const { return fOut; }
private:
	int fBreaks; bool fSpace, fPre; uint8_t fFlags, fHeading;
	std::vector<StyleRun>* fStyles; std::string fOut, fPrefix;
};
void AppendText(TextBuilder& builder, const std::string& raw) {
	for (size_t i = 0; i < raw.size();) {
		char c = raw[i];
		if (c == '&') {
			size_t semi = FindEntitySemicolon(raw, i); std::string decoded;
			if (semi != std::string::npos && semi - i <= 32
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
bool ExtractElement(const std::string& html, size_t& pos,
	const std::string& name, std::string& inner);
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
bool IsFootnoteDefinition(const std::string& attrs) {
	std::string type, role;
	GetAttr(attrs, "type", type);
	GetAttr(attrs, "role", role);
	return HasToken(type, "footnote") || HasToken(type, "endnote")
		|| HasToken(type, "rearnote") || HasToken(role, "doc-footnote")
		|| HasToken(role, "doc-endnote");
}
void CollectFootnotes(const std::string& html,
	std::map<std::string, std::string>& definitions,
	std::map<std::string, bool>& references) {
	size_t pos = 0; Tag tag;
	while (NextTag(html, pos, tag)) {
		if (tag.closing || tag.selfClosing) continue;
		std::string name = LocalName(tag.name);
		if (name == "a") {
			std::string href;
			if (GetAttr(tag.attrs, "href", href) && href.size() > 1
				&& href[0] == '#')
				references[href.substr(1)] = true;
		}
		std::string id;
		if (GetAttr(tag.attrs, "id", id) && !id.empty()
			&& IsFootnoteDefinition(tag.attrs)) {
			std::string inner;
			size_t contentPos = pos;
			ExtractElement(html, contentPos, name, inner);
			definitions[id] = inner;
		}
	}
}
std::string ReadTextUntilClose(const std::string& html, size_t& pos,
	const std::string& name);
void HtmlToText(const std::string& html, std::string& out,
	std::vector<StyleRun>* styles, int depth,
	int footnoteMode = Options::FOOTNOTES_INLINE);
bool ExtractElement(const std::string& html, size_t& pos,
	const std::string& name, std::string& inner) {
	size_t contentStart = pos, scan = pos;
	int depth = 1; Tag tag;
	while (NextTag(html, scan, tag)) {
		if (LocalName(tag.name) != name) continue;
		if (tag.closing) {
			if (--depth == 0) {
				inner = html.substr(contentStart, tag.start - contentStart);
				pos = scan; return true;
			}
		} else if (!tag.selfClosing) depth++;
	}
	inner = html.substr(contentStart); pos = html.size(); return false;
}
std::string CollapseSpaces(const std::string& raw) {
	std::string out;
	for (size_t i = 0; i < raw.size(); i++) {
		char c = raw[i];
		if (IsSpace(c)) {
			if (!out.empty() && out[out.size() - 1] != ' ') out += ' ';
		} else out += c;
	}
	if (!out.empty() && out[out.size() - 1] == ' ') out.erase(out.size() - 1);
	return out;
}
int Utf8Width(const std::string& text) {
	int width = 0;
	for (size_t i = 0; i < text.size(); i++)
		if (((uint8_t)text[i] & 0xc0) != 0x80) width++;
	return width;
}
int ClampSpan(const std::string& attrs, const char* name) {
	std::string value;
	if (!GetAttr(attrs, name, value)) return 1;
	int span = 0; bool digits = false;
	for (size_t i = 0; i < value.size(); i++) {
		if (value[i] < '0' || value[i] > '9') break;
		digits = true; span = span * 10 + (value[i] - '0');
		if (span > 64) return 64;
	}
	return !digits || span < 1 ? 1 : span;
}
struct SpanCell {
	int col, remaining;
	std::string text;
};
struct ListState {
	bool ordered;
	int counter;
};
void RenderTable(const std::string& inner, TextBuilder& builder, int depth) {
	const size_t kMaxColumns = 64, kMaxRows = 1024;
	std::vector<SpanCell> spans;
	std::vector<std::vector<std::string> > rows;
	std::string caption;
	size_t pos = 0; Tag tag;
	while (NextTag(inner, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (tag.closing || tag.selfClosing) continue;
		if (name == "caption") {
			std::string captionHtml, text;
			ExtractElement(inner, pos, "caption", captionHtml);
			HtmlToText(captionHtml, text, NULL, depth);
			caption = CollapseSpaces(text); continue;
		}
		if (name != "tr") continue;
		std::string rowHtml;
		ExtractElement(inner, pos, "tr", rowHtml);
		if (rows.size() >= kMaxRows) continue;
		std::map<int, std::string> rowMap;
		std::vector<SpanCell> nextSpans;
		for (size_t i = 0; i < spans.size(); i++) {
			if (spans[i].remaining <= 0) continue;
			if ((size_t)spans[i].col < kMaxColumns)
				rowMap[spans[i].col] = spans[i].text;
			if (spans[i].remaining > 1) {
				SpanCell carried = spans[i]; carried.remaining--;
				nextSpans.push_back(carried);
			}
		}
		spans.swap(nextSpans);
		int nextCol = 0;
		size_t cellPos = 0; Tag cellTag;
		while (NextTag(rowHtml, cellPos, cellTag)) {
			std::string cellName = LocalName(cellTag.name);
			if (cellTag.closing || cellTag.selfClosing) continue;
			if (cellName != "td" && cellName != "th") continue;
			std::string cellHtml, cellText;
			ExtractElement(rowHtml, cellPos, cellName, cellHtml);
			HtmlToText(cellHtml, cellText, NULL, depth);
			cellText = CollapseSpaces(cellText);
			int colspan = ClampSpan(cellTag.attrs, "colspan");
			int rowspan = ClampSpan(cellTag.attrs, "rowspan");
			while ((size_t)nextCol < kMaxColumns
				&& rowMap.find(nextCol) != rowMap.end())
				nextCol++;
			if ((size_t)nextCol >= kMaxColumns) break;
			int placed = 0, col = nextCol;
			for (; (size_t)col < kMaxColumns && placed < colspan; col++) {
				if (rowMap.find(col) != rowMap.end()) continue;
				rowMap[col] = placed == 0 ? cellText : std::string();
				if (rowspan > 1) {
					SpanCell cell;
					cell.col = col; cell.remaining = rowspan - 1;
					cell.text = placed == 0 ? cellText : std::string();
					spans.push_back(cell);
				}
				placed++;
			}
			nextCol = col;
		}
		int width = 0;
		for (std::map<int, std::string>::const_iterator it = rowMap.begin();
			it != rowMap.end(); ++it)
			if (it->first + 1 > width) width = it->first + 1;
		std::vector<std::string> row((size_t)width);
		for (std::map<int, std::string>::const_iterator it = rowMap.begin();
			it != rowMap.end(); ++it)
			row[(size_t)it->first] = it->second;
		rows.push_back(row);
	}
	if (rows.empty() && caption.empty()) return;
	size_t columns = 0;
	for (size_t r = 0; r < rows.size(); r++)
		if (rows[r].size() > columns) columns = rows[r].size();
	std::vector<int> widths(columns, 0);
	for (size_t r = 0; r < rows.size(); r++)
		for (size_t c = 0; c < rows[r].size(); c++) {
			int width = Utf8Width(rows[r][c]);
			if (width > widths[c]) widths[c] = width;
		}
	std::string rendered;
	if (!caption.empty()) rendered = caption;
	for (size_t r = 0; r < rows.size(); r++) {
		if (!rendered.empty()) rendered += '\n';
		std::string line;
		for (size_t c = 0; c < columns; c++) {
			if (c > 0) line += "  ";
			const std::string& cell = c < rows[r].size()
				? rows[r][c] : std::string();
			line += cell;
			int pad = widths[c] - Utf8Width(cell);
			if (pad > 0) line.append((size_t)pad, ' ');
		}
		while (!line.empty() && line[line.size() - 1] == ' ')
			line.erase(line.size() - 1);
		rendered += line;
	}
	builder.RequestBreak(2);
	builder.AppendRaw(rendered);
	builder.RequestBreak(2);
}
struct Endnote {
	std::string label, text;
};
void HtmlToText(const std::string& html, std::string& out,
	std::vector<StyleRun>* styles, int depth, int footnoteMode) {
	TextBuilder builder(styles); int skip = 0, bold = 0, italic = 0;
	int underline = 0, strike = 0, mono = 0; uint8_t heading = 0;
	std::vector<ListState> lists;
	std::map<std::string, std::string> footnoteDefs;
	std::map<std::string, bool> footnoteRefs, endnoteSeen;
	std::vector<Endnote> endnotes;
	CollectFootnotes(html, footnoteDefs, footnoteRefs);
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
		if (opening) {
			std::string id;
			if (GetAttr(tag.attrs, "id", id)
				&& footnoteDefs.find(id) != footnoteDefs.end()) {
				bool skipDefinition = footnoteMode == Options::FOOTNOTES_FILTER
					|| footnoteMode == Options::FOOTNOTES_END
					|| (footnoteMode == Options::FOOTNOTES_INLINE
						&& footnoteRefs.find(id) != footnoteRefs.end());
				if (skipDefinition) {
					std::string ignored;
					ExtractElement(html, pos, name, ignored);
					continue;
				}
			}
			if (name == "a") {
				std::string href;
				if (GetAttr(tag.attrs, "href", href) && href.size() > 1
					&& href[0] == '#') {
					std::string target = href.substr(1);
					std::map<std::string, std::string>::const_iterator it
						= footnoteDefs.find(target);
					if (it != footnoteDefs.end()) {
						std::string label = ReadTextUntilClose(html, pos, "a");
						if (footnoteMode == Options::FOOTNOTES_FILTER)
							continue;
						std::string note;
						HtmlToText(it->second, note, NULL, depth + 1,
							Options::FOOTNOTES_FILTER);
						if (footnoteMode == Options::FOOTNOTES_INLINE) {
							builder.AppendLiteral(label.empty()
								? "[" + note + "]"
								: "[" + label + ": " + note + "]");
						} else {
							builder.AppendLiteral(label.empty() ? "[?]" : label);
							if (endnoteSeen.find(target) == endnoteSeen.end()) {
								endnoteSeen[target] = true;
								Endnote endnote;
								endnote.label = label; endnote.text = note;
								endnotes.push_back(endnote);
							}
						}
						continue;
					}
				}
			}
		}
		if (opening && (name == "head" || name == "script"
				|| name == "style" || name == "defs" || name == "metadata"
				|| name == "title" || name == "desc")) {
			skip = 1; skipName = name; continue;
		}
		if (!tag.closing && (name == "img" || name == "image")) {
			std::string alt; GetAttr(tag.attrs, "alt", alt);
			alt = CollapseSpaces(alt);
			builder.RequestSpace();
			builder.AppendLiteral(alt.empty() ? "[Image]"
				: "[Image: " + alt + "]");
			builder.RequestSpace();
			continue;
		}
		if (name == "table" && opening) {
			if (depth >= 16) continue;
			std::string inner;
			ExtractElement(html, pos, "table", inner);
			RenderTable(inner, builder, depth + 1);
			continue;
		}
		if (name == "ul" || name == "ol") {
			if (opening) {
				ListState list; list.ordered = name == "ol"; list.counter = 0;
				lists.push_back(list);
			} else if (tag.closing && !lists.empty()) {
				lists.pop_back();
				builder.RequestBreak(lists.empty() ? 2 : 1);
			}
			continue;
		}
		if (name == "li") {
			if (tag.closing) {
				builder.ClearPrefix(); builder.RequestBreak(1);
			} else if (opening) {
				builder.RequestBreak(1);
				size_t level = lists.size();
				size_t indentLevel = level > 1 ? level - 1 : 0;
				if (indentLevel > 8) indentLevel = 8;
				std::string indent(indentLevel * 2, ' ');
				if (!lists.empty() && lists.back().ordered) {
					char number[32];
					sprintf(number, "%d. ", ++lists.back().counter);
					builder.SetPrefix(indent + number);
				} else builder.SetPrefix(indent + "\xe2\x80\xa2 ");
			}
			continue;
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
	if (footnoteMode == Options::FOOTNOTES_END && !endnotes.empty()) {
		builder.RequestBreak(2);
		builder.AppendLiteral("Notes");
		builder.RequestBreak(2);
		for (size_t i = 0; i < endnotes.size(); i++) {
			if (!endnotes[i].label.empty())
				builder.AppendLiteral(endnotes[i].label + ". ");
			builder.AppendLiteral(endnotes[i].text);
			builder.RequestBreak(1);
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
	int depth;
};
void ParseNav(const std::string& html, const std::string& navPath,
	std::vector<TocEntry>& toc) {
	size_t pos = 0; Tag tag; bool inToc = false;
	int navDepth = 0, listDepth = 0;
	std::string base = DirectoryOf(navPath);
	while (NextTag(html, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (name == "nav") {
			if (!tag.closing && !tag.selfClosing) {
				std::string type;
				if (!inToc && GetAttr(tag.attrs, "type", type)
					&& EqualsIgnoreCase(type, "toc")) {
					inToc = true; navDepth = 1; listDepth = 0;
				} else if (inToc) navDepth++;
			} else if (tag.closing && inToc) {
				if (--navDepth == 0) break;
			}
		} else if (inToc && (name == "ol" || name == "ul")) {
			if (!tag.closing && !tag.selfClosing) listDepth++;
			else if (tag.closing && listDepth > 0) listDepth--;
		} else if (inToc && name == "a" && !tag.closing && !tag.selfClosing) {
			std::string href;
			if (GetAttr(tag.attrs, "href", href)) {
				std::string title = ReadTextUntilClose(html, pos, "a");
				if (!title.empty() && toc.size() < kMaxTocEntries) {
					TocEntry entry; entry.title = title;
					entry.path = ResolvePath(base, href);
					entry.depth = listDepth < 1 ? 1 : listDepth > 8 ? 8
						: listDepth;
					toc.push_back(entry);
				}
			}
		}
	}
}
void ParseNCX(const std::string& xml, const std::string& ncxPath,
	std::vector<TocEntry>& toc) {
	size_t pos = 0; Tag tag; std::string title, base = DirectoryOf(ncxPath);
	bool inMap = false; int pointDepth = 0;
	while (NextTag(xml, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (name == "navmap") {
			inMap = !tag.closing && !tag.selfClosing;
			pointDepth = 0; continue;
		}
		if (!inMap) continue;
		if (name == "navpoint") {
			if (!tag.closing && !tag.selfClosing) pointDepth++;
			else if (tag.closing && pointDepth > 0) pointDepth--;
			continue;
		}
		if (tag.closing) continue;
		if (name == "text" && !tag.selfClosing)
			title = ReadTextUntilClose(xml, pos, "text");
		else if (name == "content") {
			std::string src;
			if (!title.empty() && GetAttr(tag.attrs, "src", src)
				&& toc.size() < kMaxTocEntries) {
				TocEntry entry; entry.title = title;
				entry.path = ResolvePath(base, src);
				entry.depth = pointDepth < 1 ? 1 : pointDepth > 8 ? 8
					: pointDepth;
				toc.push_back(entry); title.clear();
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
void NormalizeWhitespace(std::string& text, std::vector<StyleRun>* styles) {
	std::string out; out.reserve(text.size());
	std::vector<size_t> mapped;
	if (styles != NULL) mapped.resize(styles->size(), 0);
	size_t run = 0;
	for (size_t i = 0; i < text.size(); i++) {
		if (styles != NULL)
			while (run < styles->size() && (*styles)[run].offset <= i) {
				mapped[run] = out.size(); run++;
			}
		char c = text[i];
		if (c == '\r') continue;
		if (c == '\n') {
			size_t trailing = 0;
			for (size_t k = out.size(); k > 0 && out[k - 1] == '\n'; k--)
				trailing++;
			if (trailing < 2) out += c;
			continue;
		}
		if (c == ' ' || c == '\t') {
			size_t j = i + 1;
			while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) j++;
			if (j >= text.size() || text[j] == '\n' || text[j] == '\r') {
				i = j - 1;
				continue;
			}
			bool lineStart = out.empty() || out[out.size() - 1] == '\n';
			if (lineStart) {
				out.append(j - i, ' ');
				i = j - 1;
				continue;
			}
			out += ' ';
			i = j - 1;
			continue;
		}
		out += c;
	}
	if (styles != NULL) {
		while (run < styles->size()) { mapped[run] = out.size(); run++; }
		for (size_t i = 0; i < styles->size(); i++)
			(*styles)[i].offset = mapped[i];
	}
	text.swap(out);
}
bool IsImageMediaType(const std::string& mediaType) {
	return LowerString(mediaType).compare(0, 6, "image/") == 0;
}
bool IsFontObfuscationAlgorithm(const std::string& algorithm) {
	return EqualsIgnoreCase(algorithm, "http://www.idpf.org/2008/embedding")
		|| EqualsIgnoreCase(algorithm, "http://ns.adobe.com/pdf/enc#RC");
}
bool DetectDRM(const std::string& xml) {
	size_t pos = 0; Tag tag;
	bool hasEncrypted = false, bad = false;
	bool inEncrypted = false, allowed = false;
	while (NextTag(xml, pos, tag)) {
		std::string name = LocalName(tag.name);
		if (name == "encrypteddata") {
			if (!tag.closing && !tag.selfClosing) {
				if (inEncrypted) bad = true;
				inEncrypted = true; allowed = false; hasEncrypted = true;
			} else if (tag.closing && inEncrypted) {
				if (!allowed) bad = true;
				inEncrypted = false;
			} else if (!tag.closing && tag.selfClosing) {
				hasEncrypted = true; bad = true;
			}
		} else if (inEncrypted && name == "encryptionmethod"
			&& !tag.closing) {
			std::string algorithm;
			GetAttr(tag.attrs, "algorithm", algorithm);
			if (IsFontObfuscationAlgorithm(algorithm)) allowed = true;
			else bad = true;
		}
	}
	return hasEncrypted && bad;
}
struct Book {
	Zip zip;
	std::string opfPath, baseDir;
	std::vector<ManifestItem> manifest;
	std::map<std::string, size_t> byId;
	std::vector<size_t> documents;
	std::vector<TocEntry> toc;
	std::map<std::string, std::string> chapterTitles;
	std::string coverId, coverPath, coverMediaType;
	BookInfo info;
};
bool ParsePackage(const std::string& opf, const std::string& opfPath,
	Book& book) {
	std::vector<std::string> spine; std::string spineToc;
	bool hasItemRef = false;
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
				book.byId[item.id] = book.manifest.size();
				book.manifest.push_back(item);
			}
		} else if (name == "itemref") {
			std::string idref, linear;
			if (GetAttr(tag.attrs, "idref", idref)) {
				hasItemRef = true;
				GetAttr(tag.attrs, "linear", linear);
				if (!EqualsIgnoreCase(linear, "no")) spine.push_back(idref);
			}
		} else if (name == "spine") GetAttr(tag.attrs, "toc", spineToc);
		else if (name == "meta") {
			std::string metaName, content;
			if (GetAttr(tag.attrs, "name", metaName)
				&& EqualsIgnoreCase(metaName, "cover")
				&& GetAttr(tag.attrs, "content", content))
				book.coverId = content;
		} else if (!tag.selfClosing && (name == "title"
				|| name == "creator" || name == "description")) {
			std::string inner, value;
			if (ExtractElement(opf, pos, name, inner)) {
				HtmlToText(inner, value, NULL, 0, Options::FOOTNOTES_FILTER);
				if (name == "title" && book.info.title.empty())
					book.info.title = value;
				else if (name == "creator" && !value.empty()) {
					if (!book.info.author.empty()) book.info.author += ", ";
					book.info.author += value;
				} else if (name == "description"
					&& book.info.description.empty())
					book.info.description = value;
			}
		}
	}
	for (size_t i = 0; i < spine.size(); i++) {
		std::map<std::string, size_t>::const_iterator it
			= book.byId.find(spine[i]);
		if (it != book.byId.end()
			&& IsXHTML(book.manifest[it->second].mediaType))
			book.documents.push_back(it->second);
	}
	if (book.documents.empty() && !hasItemRef)
		for (size_t i = 0; i < book.manifest.size(); i++)
			if (IsXHTML(book.manifest[i].mediaType)
				&& !HasToken(book.manifest[i].properties, "nav"))
				book.documents.push_back(i);
	book.baseDir = DirectoryOf(opfPath);
	for (size_t i = 0; i < book.manifest.size() && book.toc.empty(); i++) {
		if (!HasToken(book.manifest[i].properties, "nav")) continue;
		std::string path = ResolvePath(book.baseDir, book.manifest[i].href);
		std::string nav;
		if (!book.zip.ReadText(path, nav)) continue;
		ParseNav(nav, path, book.toc);
	}
	if (book.toc.empty()) {
		size_t ncxIndex = book.manifest.size();
		std::map<std::string, size_t>::const_iterator it
			= book.byId.find(spineToc);
		if (!spineToc.empty() && it != book.byId.end()) ncxIndex = it->second;
		else for (size_t i = 0; i < book.manifest.size(); i++)
			if (EqualsIgnoreCase(book.manifest[i].mediaType,
					"application/x-dtbncx+xml")) { ncxIndex = i; break; }
		if (ncxIndex < book.manifest.size()) {
			std::string path = ResolvePath(book.baseDir,
				book.manifest[ncxIndex].href), ncx;
			if (book.zip.ReadText(path, ncx)) ParseNCX(ncx, path, book.toc);
		}
	}
	for (size_t i = 0; i < book.toc.size(); i++) {
		if (book.chapterTitles.find(book.toc[i].path)
			== book.chapterTitles.end())
			book.chapterTitles[book.toc[i].path] = book.toc[i].title;
		TocItem item;
		item.title = book.toc[i].title; item.path = book.toc[i].path;
		item.depth = book.toc[i].depth;
		book.info.toc.push_back(item);
	}
	size_t coverIndex = book.manifest.size();
	for (size_t i = 0; i < book.manifest.size(); i++)
		if (HasToken(book.manifest[i].properties, "cover-image")) {
			coverIndex = i; break;
		}
	std::map<std::string, size_t>::const_iterator coverIt
		= book.byId.find(book.coverId);
	if (coverIndex == book.manifest.size() && !book.coverId.empty()
		&& coverIt != book.byId.end())
		coverIndex = coverIt->second;
	if (coverIndex == book.manifest.size())
		for (size_t i = 0; i < book.manifest.size(); i++)
			if (IsImageMediaType(book.manifest[i].mediaType)
				&& (EqualsIgnoreCase(book.manifest[i].id, "cover")
					|| EqualsIgnoreCase(book.manifest[i].id, "cover-image"))) {
				coverIndex = i; break;
			}
	if (coverIndex < book.manifest.size()) {
		book.coverPath = ResolvePath(book.baseDir,
			book.manifest[coverIndex].href);
		book.coverMediaType = book.manifest[coverIndex].mediaType;
	}
	book.info.chapterCount = (int)book.documents.size();
	return true;
}
bool LoadBook(const uint8_t* data, size_t size, Book& book) {
	if (data == NULL || size == 0 || !book.zip.Open(data, size))
		return false;
	std::string opfPath, container;
	if (book.zip.ReadText("META-INF/container.xml", container)) {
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
		for (size_t i = 0; i < book.zip.fEntries.size(); i++) {
			std::string lower = LowerString(book.zip.fEntries[i].name);
			if (lower.size() > 4
				&& lower.substr(lower.size() - 4) == ".opf") {
				opfPath = book.zip.fEntries[i].name; break;
			}
		}
	}
	if (opfPath.empty()) return false;
	book.opfPath = opfPath;
	std::string encryption;
	if (book.zip.ReadText("META-INF/encryption.xml", encryption)
		&& DetectDRM(encryption))
		book.info.drmProtected = true;
	std::string opf;
	if (!book.zip.ReadText(opfPath, opf)) return false;
	return ParsePackage(opf, opfPath, book);
}
bool ExtractTextFromBook(const Book& book, std::string& text,
	std::vector<StyleRun>* styles, const Options* options) {
	text.clear();
	if (styles != NULL) styles->clear();
	if (book.info.drmProtected) return false;
	Options defaults;
	if (options == NULL) options = &defaults;
	size_t first = 0, last = book.documents.size();
	if (options->chapter > 0) {
		if ((size_t)options->chapter > book.documents.size()) return false;
		first = (size_t)options->chapter - 1; last = first + 1;
	}
	std::string separator = "\n\n";
	if (options->chapterSeparator == Options::SEPARATOR_PAGE_BREAK)
		separator = "\n\f\n";
	else if (options->chapterSeparator == Options::SEPARATOR_RULE)
		separator = "\n\n---\n\n";
	std::string result; std::vector<StyleRun> resultStyles;
	if (options->chapter == 0 && book.toc.size() > 1) {
		result = "Contents\n\n";
		if (styles != NULL) {
			StyleRun headingRun; headingRun.offset = 0; headingRun.flags = 0;
			headingRun.heading = 1; resultStyles.push_back(headingRun);
			StyleRun bodyRun; bodyRun.offset = result.size(); bodyRun.flags = 0;
			bodyRun.heading = 0; resultStyles.push_back(bodyRun);
		}
		bool firstEntry = true;
		for (size_t i = 0; i < book.toc.size(); i++) {
			if (book.toc[i].title.empty()) continue;
			size_t indent = book.toc[i].depth > 1
				? (size_t)(book.toc[i].depth - 1) * 2 : 0;
			if (result.size() + 1 + indent + book.toc[i].title.size()
				> kMaxTextSize)
				return false;
			if (!firstEntry) result += '\n';
			result.append(indent, ' ');
			result += book.toc[i].title; firstEntry = false;
		}
	}
	size_t read = 0;
	for (size_t i = first; i < last; i++) {
		std::string document, chapter;
		std::vector<StyleRun> chapterStyles;
		std::string path = ResolvePath(book.baseDir,
			book.manifest[book.documents[i]].href);
		if (!book.zip.ReadText(path, document)) continue;
		read++;
		HtmlToText(document, chapter, styles != NULL ? &chapterStyles : NULL,
			0, options->footnoteMode);
		if (chapter.empty()) continue;
		std::map<std::string, std::string>::const_iterator titleIt
			= book.chapterTitles.find(path);
		if (titleIt != book.chapterTitles.end()
			&& !StartsWithIgnoreCase(chapter, titleIt->second)) {
			std::string combined = titleIt->second + "\n\n" + chapter;
			if (styles != NULL) {
				std::vector<StyleRun> combinedStyles;
				StyleRun headingRun; headingRun.offset = 0;
				headingRun.flags = 0; headingRun.heading = 1;
				PushStyle(combinedStyles, headingRun);
				AppendRuns(combinedStyles, chapterStyles,
					titleIt->second.size() + 2);
				chapterStyles.swap(combinedStyles);
			}
			chapter.swap(combined);
		}
		size_t separatorSize = result.empty() ? 0 : separator.size();
		if (result.size() + separatorSize + chapter.size() > kMaxTextSize)
			return false;
		if (styles != NULL) {
			size_t chapterStart = result.size() + separatorSize;
			if (separatorSize > 0 && !resultStyles.empty()
				&& (resultStyles.back().flags != 0
					|| resultStyles.back().heading != 0)) {
				StyleRun bodyRun; bodyRun.offset = result.size();
				bodyRun.flags = 0; bodyRun.heading = 0;
				PushStyle(resultStyles, bodyRun);
			}
			AppendRuns(resultStyles, chapterStyles, chapterStart);
		}
		if (separatorSize > 0) result += separator;
		result += chapter;
	}
	if (read == 0) return false;
	if (!result.empty()) result += '\n';
	if (options->normalizeWhitespace)
		NormalizeWhitespace(result, styles != NULL ? &resultStyles : NULL);
	text = result;
	if (styles != NULL) styles->swap(resultStyles);
	return true;
}
std::string EscapeHtml(const std::string& value) {
	std::string out;
	for (size_t i = 0; i < value.size(); i++) {
		switch (value[i]) {
			case '&': out += "&amp;"; break;
			case '<': out += "&lt;"; break;
			case '>': out += "&gt;"; break;
			case '"': out += "&quot;"; break;
			case '\'': out += "&#39;"; break;
			default: out += value[i]; break;
		}
	}
	return out;
}
void StripElement(std::string& html, const std::string& name) {
	size_t pos = 0; Tag tag; std::string out; size_t copy = 0;
	while (NextTag(html, pos, tag)) {
		if (LocalName(tag.name) != name || tag.closing) continue;
		out.append(html, copy, tag.start - copy);
		if (tag.selfClosing) { copy = pos; continue; }
		size_t scan = pos; int depth = 1; Tag innerTag;
		while (NextTag(html, scan, innerTag)) {
			if (LocalName(innerTag.name) != name) continue;
			if (innerTag.closing) {
				if (--depth == 0) break;
			} else if (!innerTag.selfClosing) depth++;
		}
		copy = scan; pos = scan;
	}
	out.append(html, copy, std::string::npos);
	html.swap(out);
}
bool ExtractBody(const std::string& document, std::string& body) {
	size_t pos = 0; Tag tag;
	while (NextTag(document, pos, tag)) {
		if (tag.closing || LocalName(tag.name) != "body") continue;
		if (tag.selfClosing) { body.clear(); return true; }
		ExtractElement(document, pos, "body", body);
		return true;
	}
	return false;
}
bool ExtractHTMLFromBook(const Book& book, std::string& html,
	const Options* options) {
	html.clear();
	if (book.info.drmProtected) return false;
	Options defaults;
	if (options == NULL) options = &defaults;
	size_t first = 0, last = book.documents.size();
	if (options->chapter > 0) {
		if ((size_t)options->chapter > book.documents.size()) return false;
		first = (size_t)options->chapter - 1; last = first + 1;
	}
	std::string result = "<!DOCTYPE html>\n<html>\n<head>\n"
		"<meta charset=\"utf-8\">\n<title>";
	result += EscapeHtml(book.info.title.empty() ? "EPUB" : book.info.title);
	result += "</title>\n<style>\n"
		"body { font-family: serif; line-height: 1.5; max-width: 42em;"
		" margin: 0 auto; padding: 1em; }\n"
		"h1, h2, h3, h4, h5, h6 { line-height: 1.2; }\n"
		"blockquote { margin-left: 1.5em; }\n"
		"pre { white-space: pre-wrap; }\n"
		"img { max-width: 100%; }\n"
		"table { border-collapse: collapse; }\n"
		"td, th { border: 1px solid #999; padding: 0.25em 0.5em; }\n"
		".chapter-rule { margin: 2em 0; }\n"
		".page-break { break-before: page; page-break-before: always; }\n"
		"</style>\n</head>\n<body>\n";
	bool firstChapter = true; size_t read = 0;
	for (size_t i = first; i < last; i++) {
		std::string document, body;
		std::string path = ResolvePath(book.baseDir,
			book.manifest[book.documents[i]].href);
		if (!book.zip.ReadText(path, document)) continue;
		read++;
		if (!ExtractBody(document, body)) body = document;
		StripElement(body, "script");
		StripElement(body, "style");
		std::string title;
		std::map<std::string, std::string>::const_iterator titleIt
			= book.chapterTitles.find(path);
		if (titleIt != book.chapterTitles.end()) title = titleIt->second;
		std::string prefix;
		if (!title.empty()) {
			std::string plain;
			HtmlToText(body, plain, NULL, 0, Options::FOOTNOTES_FILTER);
			if (!StartsWithIgnoreCase(plain, title))
				prefix = "<h1 class=\"chapter-title\">" + EscapeHtml(title)
					+ "</h1>\n";
		}
		if (!firstChapter) {
			if (options->chapterSeparator == Options::SEPARATOR_RULE)
				result += "<hr class=\"chapter-rule\">\n";
		}
		bool pageBreak = !firstChapter
			&& options->chapterSeparator == Options::SEPARATOR_PAGE_BREAK;
		std::string section = pageBreak
			? "<section class=\"chapter page-break\">\n"
			: "<section class=\"chapter\">\n";
		section += prefix; section += body;
		if (!body.empty() && body[body.size() - 1] != '\n') section += '\n';
		section += "</section>\n";
		if (result.size() + section.size() + 32 > kMaxTextSize) return false;
		result += section;
		firstChapter = false;
	}
	if (read == 0) return false;
	result += "</body>\n</html>\n";
	html.swap(result);
	return true;
}
std::string GuessImageType(const std::string& image) {
	if (image.size() >= 8 && (uint8_t)image[0] == 0x89
		&& image.compare(1, 3, "PNG") == 0)
		return "image/png";
	if (image.size() >= 3 && (uint8_t)image[0] == 0xff
		&& (uint8_t)image[1] == 0xd8)
		return "image/jpeg";
	if (image.size() >= 6 && (image.compare(0, 3, "GIF") == 0))
		return "image/gif";
	if (image.size() >= 12 && image.compare(0, 4, "RIFF") == 0
		&& image.compare(8, 4, "WEBP") == 0)
		return "image/webp";
	return "application/octet-stream";
}
bool ExtractCoverFromBook(const Book& book, std::string& image,
	std::string& mediaType) {
	image.clear(); mediaType.clear();
	if (book.info.drmProtected || book.coverPath.empty()) return false;
	if (!book.zip.Read(book.coverPath, image) || image.empty()) return false;
	mediaType = book.coverMediaType;
	if (mediaType.empty()) mediaType = GuessImageType(image);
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
bool Inspect(const uint8_t* data, size_t size, BookInfo& info) {
	info = BookInfo();
	Book book;
	if (!LoadBook(data, size, book)) return false;
	info = book.info;
	return true;
}
bool ExtractText(const uint8_t* data, size_t size, std::string& text,
	std::vector<StyleRun>* styles, const Options* options) {
	text.clear();
	if (styles != NULL) styles->clear();
	Book book;
	if (!LoadBook(data, size, book)) return false;
	return ExtractTextFromBook(book, text, styles, options);
}
bool ExtractHTML(const uint8_t* data, size_t size, std::string& html,
	const Options* options) {
	html.clear();
	Book book;
	if (!LoadBook(data, size, book)) return false;
	return ExtractHTMLFromBook(book, html, options);
}
bool ExtractCover(const uint8_t* data, size_t size, std::string& image,
	std::string& mediaType) {
	image.clear(); mediaType.clear();
	Book book;
	if (!LoadBook(data, size, book)) return false;
	return ExtractCoverFromBook(book, image, mediaType);
}
}	// namespace EPUBCore
