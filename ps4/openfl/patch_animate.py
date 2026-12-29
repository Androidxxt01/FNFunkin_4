#!/usr/bin/env python3
"""Patch flixel-animate for software/blit rendering (PS4 Cairo, no context3D).

On PS4 (Cairo backend), FlxG.renderBlit is true, FlxCamera.canvas is null, and
FlxG.stage.context3D is null. flixel-animate's #if !flash paths assume
renderTile + OpenGLRenderer, causing Null Object Reference in
FilterRenderer.renderToBitmap() / maskFrame() / bakeFilters() / applyFilter().
"""
import pathlib
import sys

FLXANIMATE_OLD_CHECK = (
    "\t\t#else\n"
    "\t\treturn isAnimate && useRenderTexture && (alpha != 1 || shader != null || (blend != null && blend != NORMAL));\n"
    "\t\t#end\n"
)
FLXANIMATE_NEW_CHECK = (
    "\t\t#else\n"
    "\t\t#if ps4\n"
    "\t\treturn false;\n"
    "\t\t#end\n"
    "\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t\treturn false;\n"
    "\t\treturn isAnimate && useRenderTexture && (alpha != 1 || shader != null || (blend != null && blend != NORMAL));\n"
    "\t\t#end\n"
)

FLXANIMATE_OLD_PIXELS = (
    "\t\t\t#else\n"
    "\t\t\tframePixels = FilterRenderer.renderToBitmap((camera:FlxCamera, matrix:FlxMatrix) ->\n"
)
FLXANIMATE_NEW_PIXELS = (
    "\t\t\t#else\n"
    "\t\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t\t{\n"
    "\t\t\t\tframePixels = FilterRenderer.getBitmap((cam, m) ->\n"
    "\t\t\t\t{\n"
    "\t\t\t\t\tm.concat(mat);\n"
    "\t\t\t\t\ttimeline.draw(cam, m, null, NORMAL, true, null);\n"
    "\t\t\t\t}, bounds, false);\n"
    "\t\t\t}\n"
    "\t\t\telse\n"
    "\t\t\tframePixels = FilterRenderer.renderToBitmap((camera:FlxCamera, matrix:FlxMatrix) ->\n"
)

FILTER_OLD_MASK = (
    "\tpublic static function maskFrame(frame:Frame, currentFrame:Int, layer:Layer):Null<AtlasInstance>\n"
    "\t{\n"
    "\t\tvar masker = layer.parentLayer;\n"
)
FILTER_NEW_MASK = (
    "\tpublic static function maskFrame(frame:Frame, currentFrame:Int, layer:Layer):Null<AtlasInstance>\n"
    "\t{\n"
    "\t\t#if ps4\n"
    "\t\treturn null;\n"
    "\t\t#end\n"
    "\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t\treturn null;\n"
    "\t\tvar masker = layer.parentLayer;\n"
)

FILTER_OLD_RENDER_TO_BMP = (
    "\tstatic function renderToBitmap(draw:(FlxCamera, FlxMatrix) -> Void):Null<BitmapData>\n"
)
FILTER_NEW_RENDER_TO_BMP = (
    "\tpublic static function getBitmap(draw:(FlxCamera, FlxMatrix) -> Void, rect:FlxRect, forceDirty:Bool = true):BitmapData\n"
    "\t{\n"
    "\t\tvar w:Int = Std.int(Math.max(1, Math.ceil(rect.width)));\n"
    "\t\tvar h:Int = Std.int(Math.max(1, Math.ceil(rect.height)));\n"
    "\t\tvar cam = CamPool.getForBounds(rect);\n"
    "\t\tif (cam.buffer == null || cam.buffer.width < w || cam.buffer.height < h)\n"
    "\t\t{\n"
    "\t\t\tvar lastBuffer = cam.buffer;\n"
    "\t\t\tvar newW:Int = lastBuffer != null ? Std.int(Math.max(lastBuffer.width, w)) : w;\n"
    "\t\t\tvar newH:Int = lastBuffer != null ? Std.int(Math.max(lastBuffer.height, h)) : h;\n"
    "\t\t\tcam.buffer = new BitmapData(newW, newH, true, 0);\n"
    "\t\t\tif (lastBuffer != null)\n"
    "\t\t\t{\n"
    "\t\t\t\tlastBuffer.dispose();\n"
    "\t\t\t\tlastBuffer.disposeImage();\n"
    "\t\t\t}\n"
    "\t\t}\n"
    "\t\tcam.buffer.lock();\n"
    "\t\tcam.buffer.fillRect(new Rectangle(0, 0, cam.buffer.width, cam.buffer.height), flixel.util.FlxColor.TRANSPARENT);\n"
    "\t\tvar mat = new FlxMatrix();\n"
    "\t\tmat.translate(-rect.left, -rect.top);\n"
    "\t\tfinal lastDirtyCall:Bool = Frame.__isDirtyCall;\n"
    "\t\tFrame.__isDirtyCall = forceDirty;\n"
    "\t\tdraw(cam, mat);\n"
    "\t\tFrame.__isDirtyCall = lastDirtyCall;\n"
    "\t\tvar bitmap = new BitmapData(w, h, true, 0);\n"
    "\t\tbitmap.copyPixels(cam.buffer, bitmap.rect, new Point(), null, null, true);\n"
    "\t\tcam.buffer.unlock();\n"
    "\t\tcam.put();\n"
    "\t\treturn bitmap;\n"
    "\t}\n"
    "\n"
    "\tstatic function renderToBitmap(draw:(FlxCamera, FlxMatrix) -> Void):Null<BitmapData>\n"
)

FILTER_OLD_BAKE = (
    "\tpublic static function bakeFilters(movieclip:MovieClipInstance, frameIndex:Int, filters:Array<BitmapFilter>, scale:FlxPoint,\n"
    "\t\t\tquality:FilterQuality = MEDIUM):AtlasInstance\n"
    "\t{\n"
    "\t\tvar bitmap:BitmapData;\n"
)
FILTER_NEW_BAKE = (
    "\tpublic static function bakeFilters(movieclip:MovieClipInstance, frameIndex:Int, filters:Array<BitmapFilter>, scale:FlxPoint,\n"
    "\t\t\tquality:FilterQuality = MEDIUM):AtlasInstance\n"
    "\t{\n"
    "\t\t#if ps4\n"
    "\t\t// On PS4 Piglet (GLES2), FilterRenderer's multi-pass FBO blur + glReadPixels\n"
    "\t\t// stalls/freezes when baking movieclip blur filters (e.g. Nene blush in CharSelect).\n"
    "\t\t// Returning null lets MovieClipInstance render its timeline directly.\n"
    "\t\treturn null;\n"
    "\t\t#end\n"
    "\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t{\n"
    "\t\t\tvar b = movieclip.getBounds(frameIndex, null, null, false);\n"
    "\t\t\tvar bmp = getBitmap((cam, mat) -> movieclip._drawTimeline(cam, frameIndex, 0, mat, null, NORMAL, false, null), b);\n"
    "\t\t\tvar frame = FlxGraphic.fromBitmapData(bmp).imageFrame.frame;\n"
    "\t\t\tframe.parent.persist = true;\n"
    "\t\t\tframe.parent.destroyOnNoUse = false;\n"
    "\t\t\tvar mat = new FlxMatrix();\n"
    "\t\t\tmat.translate(b.left, b.top);\n"
    "\t\t\tvar element = new AtlasInstance();\n"
    "\t\t\telement.frame = frame;\n"
    "\t\t\telement.matrix = mat;\n"
    "\t\t\treturn element;\n"
    "\t\t}\n"
    "\t\tvar bitmap:BitmapData;\n"
)

FILTER_OLD_APPLY = (
    "\tpublic static function applyFilter(?target:BitmapData, bitmap:BitmapData, filters:Array<BitmapFilter>, ?point:Point):BitmapData\n"
    "\t{\n"
    "\t\tif (target == null)\n"
)
FILTER_NEW_APPLY = (
    "\tpublic static function applyFilter(?target:BitmapData, bitmap:BitmapData, filters:Array<BitmapFilter>, ?point:Point):BitmapData\n"
    "\t{\n"
    "\t\t#if ps4\n"
    "\t\treturn bitmap;\n"
    "\t\t#end\n"
    "\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t\treturn bitmap;\n"
    "\t\tif (target == null)\n"
)

FILTER_OLD_SHADER = (
    "\tpublic static function renderWithShader(target:BitmapData, bitmap:BitmapData, shader:Shader):Void @:privateAccess\n"
    "\t{\n"
    "\t\tvar renderer = FilterRenderer.renderer;\n"
)
FILTER_NEW_SHADER = (
    "\tpublic static function renderWithShader(target:BitmapData, bitmap:BitmapData, shader:Shader):Void @:privateAccess\n"
    "\t{\n"
    "\t\t#if ps4\n"
    "\t\treturn;\n"
    "\t\t#end\n"
    "\t\tif (FlxG.renderBlit || FlxG.stage == null || FlxG.stage.context3D == null)\n"
    "\t\t\treturn;\n"
    "\t\tvar renderer = FilterRenderer.renderer;\n"
)

MOVIECLIP_OLD_BAKE = (
    "\tfunction _bakeFilters(?filters:Array<BitmapFilter>, frameIndex:Int):Void\n"
    "\t{\n"
    "\t\tif (filters == null || filters.length <= 0)\n"
    "\t\t{\n"
    "\t\t\t_dirty = false;\n"
    "\t\t\treturn;\n"
    "\t\t}\n"
)
MOVIECLIP_NEW_BAKE = (
    "\tfunction _bakeFilters(?filters:Array<BitmapFilter>, frameIndex:Int):Void\n"
    "\t{\n"
    "\t\t#if ps4\n"
    "\t\t_dirty = false;\n"
    "\t\treturn;\n"
    "\t\t#end\n"
    "\t\tif (filters == null || filters.length <= 0)\n"
    "\t\t{\n"
    "\t\t\t_dirty = false;\n"
    "\t\t\treturn;\n"
    "\t\t}\n"
)


def apply_replacements(path: pathlib.Path, pairs: list[tuple[str, str]]) -> bool:
    source = path.read_text(encoding="utf-8")
    changed = False
    for old, new in pairs:
        if new in source:
            continue
        if old not in source:
            print(f"pattern not found in {path}:\n{old[:120]}...", file=sys.stderr)
            return False
        source = source.replace(old, new, 1)
        changed = True
    if changed:
        path.write_text(source, encoding="utf-8")
        print(f"patched: {path}")
    else:
        print(f"already patched: {path}")
    return True


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: patch_animate.py <haxelib root dir>", file=sys.stderr)
        return 2

    root = pathlib.Path(sys.argv[1])
    if not root.is_dir():
        print(f"missing path: {root}", file=sys.stderr)
        return 2

    flx_targets = [
        p for p in root.glob("**/FlxAnimate.hx")
        if p.parts[-2:] == ("animate", "FlxAnimate.hx")
    ]
    filter_targets = [
        p for p in root.glob("**/FilterRenderer.hx")
        if p.parts[-3:] == ("animate", "internal", "FilterRenderer.hx")
    ]
    movieclip_targets = [
        p for p in root.glob("**/MovieClipInstance.hx")
        if p.parts[-4:] == ("animate", "internal", "elements", "MovieClipInstance.hx")
    ]

    if not flx_targets:
        print("animate/FlxAnimate.hx not found", file=sys.stderr)
        return 1
    if not filter_targets:
        print("animate/internal/FilterRenderer.hx not found", file=sys.stderr)
        return 1
    if not movieclip_targets:
        print("animate/internal/elements/MovieClipInstance.hx not found", file=sys.stderr)
        return 1

    ok = True
    for p in flx_targets:
        ok &= apply_replacements(p, [
            (FLXANIMATE_OLD_CHECK, FLXANIMATE_NEW_CHECK),
            (FLXANIMATE_OLD_PIXELS, FLXANIMATE_NEW_PIXELS),
        ])
    for p in filter_targets:
        ok &= apply_replacements(p, [
            (FILTER_OLD_MASK, FILTER_NEW_MASK),
            (FILTER_OLD_RENDER_TO_BMP, FILTER_NEW_RENDER_TO_BMP),
            (FILTER_OLD_BAKE, FILTER_NEW_BAKE),
            (FILTER_OLD_APPLY, FILTER_NEW_APPLY),
            (FILTER_OLD_SHADER, FILTER_NEW_SHADER),
        ])
    for p in movieclip_targets:
        ok &= apply_replacements(p, [
            (MOVIECLIP_OLD_BAKE, MOVIECLIP_NEW_BAKE),
        ])

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
