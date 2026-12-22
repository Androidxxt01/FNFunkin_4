package;

import flixel.FlxGame;
import flixel.FlxG;
import flixel.FlxState;
import flixel.FlxSprite;
import flixel.util.FlxColor;
import openfl.display.BitmapData;
import openfl.display.Sprite;

// Compile the patched Lime native sources straight into the application and
// link them with the PS4 toolchain. STATIC_LINK makes the Lime CFFI prims
// register through static initializers instead of a runtime library load.
// PS4 renders through Lime's Cairo software path, so the toolkit groups are
// cairo/pixman/freetype/zlib/lzma with no GL, SDL, or Piglet.
@:buildXml("
<import name='${PS4_LIME_PROJECT}/project/Build.xml' />
<target id='default'>
	<target id='haxe' />
</target>
<target id='haxe'>
	<files id='lime' />
	<files id='native-toolkit-cairo' if='LIME_CAIRO' />
	<files id='native-toolkit-pixman' if='LIME_PIXMAN' />
	<files id='native-toolkit-freetype' if='LIME_FREETYPE' />
	<files id='native-toolkit-zlib' if='LIME_ZLIB' />
	<files id='native-toolkit-lzma' if='LIME_LZMA' />
</target>
<compiler id='ps4'>
	<flag value='-DSTATIC_LINK' />
</compiler>
")
class Main extends Sprite {
	public function new() {
		super();
		// 0x0 makes FlxGame use the window size from project.xml (1280x720 by
		// default); PS4Application upscales that surface to 1920x1080.
		addChild(new FlxGame(0, 0, GameState));
	}
}

class GameState extends FlxState {
	var marker:FlxSprite;

	override public function create():Void {
		super.create();
		FlxG.camera.bgColor = FlxColor.fromRGB(0, 0, 160);

		var asset:BitmapData = FlxG.assets.getBitmapData("assets/bfIcon.png");
		if (asset != null) {
			marker = new FlxSprite(80, 232).loadGraphic(asset);
		} else {
			marker = new FlxSprite(80, 312).makeGraphic(96, 96, FlxColor.WHITE);
		}
		add(marker);
	}

	override public function update(elapsed:Float):Void {
		super.update(elapsed);
		if (FlxG.keys.pressed.LEFT) marker.x -= 5;
		if (FlxG.keys.pressed.RIGHT) marker.x += 5;
		if (FlxG.keys.pressed.UP) marker.y -= 5;
		if (FlxG.keys.pressed.DOWN) marker.y += 5;
	}
}
