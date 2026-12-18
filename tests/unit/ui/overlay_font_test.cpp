#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <rex/ui/imgui_drawer.h>

TEST_CASE("Overlay font atlas supports localized achievement glyphs", "[ui][fonts]") {
  // Building the atlas uses only CPU memory, and requires no window or GPU.
  rex::ui::ImGuiDrawer drawer(nullptr, 0);
  ImFontAtlas* atlas = drawer.GetIO().Fonts;
  REQUIRE(atlas->Fonts.Size > 0);
  unsigned char* pixels = nullptr;
  int width = 0, height = 0;
  atlas->GetTexDataAsRGBA32(&pixels, &width, &height);
  REQUIRE(pixels != nullptr);
  REQUIRE(width > 0);
  REQUIRE(height > 0);
  ImFont* font = atlas->Fonts[0];
  REQUIRE(font->IsGlyphInFont('A'));
#if !REX_PLATFORM_WIN32
  if (font->Sources.Size == 1) {
    SKIP("No packaged or system fallback font is installed on this host");
  }
#endif
  // Russian, Greek, and Polish. Assert the real glyph is available rather
  // than the fallback question mark returned by normal font lookup.
  for (ImWchar codepoint : {ImWchar(0x0414), ImWchar(0x0451), ImWchar(0x03A9),
                           ImWchar(0x0142)}) {
    CHECK(font->IsGlyphInFont(codepoint));
    CHECK(font->GetFontBaked(10.0f)->FindGlyphNoFallback(codepoint) != nullptr);
  }
}
