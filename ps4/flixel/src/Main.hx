package;

import flixel.FlxGame;
import flixel.FlxG;
import flixel.FlxState;
import flixel.FlxSprite;
import flixel.util.FlxColor;
import openfl.display.Sprite;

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
