package;

import flixel.FlxGame;
import flixel.FlxG;
import flixel.FlxState;
import flixel.FlxSprite;
import flixel.util.FlxColor;
import openfl.display.Sprite;

// Compile the patched Lime native sources straight into the application and
// link them with the PS4 toolchain. STATIC_LINK makes the Lime CFFI prims
// register through static initializers instead of a runtime library load.
@:buildXml("
<import name='${PS4_LIME_PROJECT}/project/Build.xml' />
<target id='default'>
	<target id='haxe' />
</target>
<target id='haxe'>
	<files id='lime' />
	<files id='native-toolkit-glad' if='LIME_GLAD' />
	<files id='native-toolkit-zlib' if='LIME_ZLIB' />
	<files id='native-toolkit-lzma' if='LIME_LZMA' />
</target>
<compiler id='ps4'>
	<flag value='-DPS4' />
	<flag value='-DSTATIC_LINK' />
</compiler>
")
class Main extends Sprite {
	public function new() {
		super();
		addChild(new FlxGame(1920, 1080, GameState));
	}
}

class GameState extends FlxState {
	var marker:FlxSprite;

	override public function create():Void {
		super.create();
		FlxG.camera.bgColor = FlxColor.fromRGB(0, 0, 160);
		marker = new FlxSprite(80, 500).makeGraphic(96, 96, FlxColor.WHITE);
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
