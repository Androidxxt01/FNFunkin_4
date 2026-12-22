#include <graphics/format/PNG.h>
#include <graphics/format/JPEG.h>
#include <graphics/format/BMP.h>
#include <graphics/format/SVG.h>
#include <graphics/ImageBuffer.h>
#include <utils/File.h>
#include <cstring>
#include <vector>

#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

namespace lime {
bool PNG::Decode(Resource *resource, ImageBuffer *imageBuffer) {
  if (!resource || !imageBuffer) return false;
  std::vector<unsigned char> file;
  const unsigned char *input = nullptr;
  int length = 0;
  if (resource->data && resource->data->b && resource->data->length > 0) {
    input = resource->data->b; length = resource->data->length;
  } else if (resource->path) {
    File f(resource->path, "rb");
    if (!f.handle) return false;
    int64_t size = f.Seek(0, 2);
    if (size <= 0 || size > 0x7fffffff || f.Seek(0, 0) < 0) { f.Close(); return false; }
    file.resize((size_t)size);
    size_t got = f.Read(file.data(), file.size()); f.Close();
    if (got != file.size()) return false;
    input = file.data(); length = (int)file.size();
  } else return false;
  int w=0,h=0,channels=0;
  stbi_uc *pixels=stbi_load_from_memory(input,length,&w,&h,&channels,4);
  if (!pixels || w<=0 || h<=0) { if (pixels) stbi_image_free(pixels); return false; }
  if (w > 16384 || h > 16384) { stbi_image_free(pixels); return false; }
  const size_t need = (size_t)w * (size_t)h * 4;
  imageBuffer->Resize(w,h,32);
  if (!imageBuffer->data || !imageBuffer->data->buffer) { stbi_image_free(pixels); return false; }
  unsigned char *dst = imageBuffer->data->buffer->b;
  if (dst == nullptr || imageBuffer->data->buffer->length < (int)need) {
    stbi_image_free(pixels);
    return false;
  }
  memcpy(dst,pixels,need);
  stbi_image_free(pixels);
  imageBuffer->format=RGBA32;
  imageBuffer->transparent=true;
  return true;
}
bool PNG::Encode(ImageBuffer*, Bytes*) { return false; }
bool JPEG::Decode(Resource*, ImageBuffer*) { return false; }
bool JPEG::Encode(ImageBuffer*, Bytes*, int) { return false; }
bool BMP::Decode(Resource*, ImageBuffer*) { return false; }
bool BMP::Encode(ImageBuffer*, Bytes*) { return false; }
bool SVG::Decode(Resource*, ImageBuffer*) { return false; }
bool SVG::DecodeSized(Resource*, int, int, ImageBuffer*) { return false; }
}
