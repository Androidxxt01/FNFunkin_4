// Minimal Haxe -> PS4 native binding test.
//
// The Haxe side only knows about these extern functions. The C++ side lives
// in native/ps4_native.cpp and is pulled into the hxcpp build by @:buildXml.

@:buildXml('<files id="haxe">
  <compilerflag value="-include${NATIVE_DIR}/ps4_native.h"/>
  <file name="${NATIVE_DIR}/ps4_native.cpp"/>
</files>')
extern class Ps4 {
  @:native("ps4_init")            static function init():Bool;
  @:native("ps4_shutdown")        static function shutdown():Void;
  @:native("ps4_clear")           static function clear(r:Int, g:Int, b:Int):Void;
  @:native("ps4_draw_rect")       static function drawRect(x:Int, y:Int, w:Int, h:Int, r:Int, g:Int, b:Int):Void;
  @:native("ps4_present")         static function present(frame:Int):Void;
  @:native("ps4_pad_update")      static function padUpdate():Void;
  @:native("ps4_pad_cross_pressed") static function padCrossPressed():Bool;
  @:native("ps4_pad_options_pressed") static function padOptionsPressed():Bool;
  @:native("ps4_sleep_ms")        static function sleepMs(ms:Int):Void;
}

class Main {
  static var logReady = false;

  static function log(msg:String):Void {
    try {
      if (!logReady) {
        if (!sys.FileSystem.exists("/data/funkin")) {
          sys.FileSystem.createDirectory("/data/funkin");
        }
        logReady = true;
      }
      var f = sys.io.File.append("/data/funkin/log.txt", false);
      f.writeString(msg + "\n");
      f.close();
    } catch (e:Dynamic) {
      // Keep the demo alive even if the filesystem is read-only.
    }
  }

  static function main():Void {
    log("=== FNF PS4 Haxe demo boot ===");

    // Exercise hxcpp's real PS4 thread attach/GC path before using the APIs.
    var threadDone = new sys.thread.Lock();
    sys.thread.Thread.create(function() {
      threadDone.release();
    });
    threadDone.wait();
    log("pthread smoke test ok");

    if (!Ps4.init()) {
      log("ps4_init failed");
      return;
    }
    log("ps4_init ok");

    var frame = 0;
    var colorIndex = 0;
    var colors:Array<Array<Int>> = [[255, 255, 255], [255, 128, 0]];

    while (true) {
      Ps4.padUpdate();

      if (Ps4.padCrossPressed()) {
        colorIndex = 1 - colorIndex;
        log("X pressed -> square color " + colorIndex);
      }

      if (Ps4.padOptionsPressed()) {
        log("Options pressed -> exiting");
        break;
      }

      var x = (frame * 6) % (1920 - 200);
      Ps4.clear(0, 0, 160);
      var c = colors[colorIndex];
      Ps4.drawRect(x, 440, 200, 200, c[0], c[1], c[2]);
      Ps4.present(frame);
      frame++;
    }

    Ps4.shutdown();
    log("=== demo exit ===");
  }
}
