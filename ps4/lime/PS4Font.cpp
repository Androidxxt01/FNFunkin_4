// PS4 keeps text out of this cycle: FreeType is not part of the build, so the
// Font API stays linkable and reports that no face could be loaded.
#include <text/Font.h>

namespace lime
{

	void *Font::library = nullptr;

	void Font::InitializeLibrary() {}
	void Font::ShutdownLibrary() {}

	Font::Font(Resource *, int) : face(nullptr), faceMemory(nullptr) {}
	Font::~Font() {}

	int Font::GetAscender() { return 0; }
	int Font::GetDescender() { return 0; }
	wchar_t *Font::GetFamilyName() { return nullptr; }
	int Font::GetGlyphIndex(const char *) { return 0; }
	void *Font::GetGlyphIndices(const char *) { return nullptr; }
	void *Font::GetGlyphMetrics(int) { return nullptr; }
	void *Font::GetKerning(int, int) { return nullptr; }
	int Font::GetHeight() { return 0; }
	int Font::GetNumGlyphs() { return 0; }
	int Font::GetUnderlinePosition() { return 0; }
	int Font::GetUnderlineThickness() { return 0; }
	int Font::GetStrikethroughPosition() { return 0; }
	int Font::GetStrikethroughThickness() { return 0; }
	int Font::GetUnitsPerEM() { return 0; }
	int Font::RenderGlyph(int, Bytes *, int, int) { return 0; }
	int Font::RenderGlyphs(int *, int, Bytes *, int) { return 0; }
	void Font::SetSize(size_t) {}

} // namespace lime
