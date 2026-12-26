package;

import flixel.FlxGame;
import flixel.FlxG;
import flixel.FlxState;
import flixel.FlxSprite;
import flixel.util.FlxColor;
import openfl.display.BitmapData;
import openfl.display.Sprite;
import openfl.events.Event;
import openfl.text.TextField;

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
// PS4Milestone() lives in PS4Application.cpp (namespace lime): it updates the
// crash handler's last-milestone slot as well as writing to klog.
@:cppFileCode("namespace lime { void PS4Milestone(const char *text); }")
class Main extends Sprite {
	static var firstTextFieldLogged = false;

	// Records a startup marker in klog and in the crash handler's last
	// milestone slot.
	public static function milestone(text:String):Void {
		untyped __cpp__("::lime::PS4Milestone(({0}).c_str())", text);
	}

	public function new() {
		super();

		// FlxGame switches to FlxSplash as soon as it receives ADDED_TO_STAGE;
		// FlxSplash.create() creates and adds the first TextField. Attach the
		// stage listener before adding the game so that addChild is observed.
		FlxG.signals.preStateCreate.add(onPreStateCreate);
		if (stage != null) {
			stage.addEventListener(Event.ADDED, onStageAdded, true);
		} else {
			addEventListener(Event.ADDED_TO_STAGE, onMainAddedToStage);
		}

		// 0x0 makes FlxGame use the window size from project.xml (1280x720 by
		// default); PS4Application upscales that surface to 1920x1080.
		addChild(new FlxGame(0, 0, GameState));
	}

	function onMainAddedToStage(_:Event):Void {
		removeEventListener(Event.ADDED_TO_STAGE, onMainAddedToStage);
		if (stage != null) stage.addEventListener(Event.ADDED, onStageAdded, true);
	}

	function onStageAdded(event:Event):Void {
		if (!firstTextFieldLogged && Std.isOfType(event.target, TextField)) {
			firstTextFieldLogged = true;
			milestone("haxe: first TextField added to stage");
		}
	}

	function onPreStateCreate(state:FlxState):Void {
		var cls = state == null ? "null" : Type.getClassName(Type.getClass(state));
		if (cls == null) cls = "?";
		milestone("haxe: preStateCreate " + cls);
	}
}

class GameState extends FlxState {
	static var firstUpdateLogged = false;
	static var firstDrawLogged = false;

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
		if (!firstUpdateLogged) {
			firstUpdateLogged = true;
			Main.milestone("haxe: GameState first update");
		}
		super.update(elapsed);
		if (FlxG.keys.pressed.LEFT) marker.x -= 5;
		if (FlxG.keys.pressed.RIGHT) marker.x += 5;
		if (FlxG.keys.pressed.UP) marker.y -= 5;
		if (FlxG.keys.pressed.DOWN) marker.y += 5;
	}

	override public function draw():Void {
		if (!firstDrawLogged) {
			firstDrawLogged = true;
			Main.milestone("haxe: GameState first draw");
		}
		super.draw();
	}
}
