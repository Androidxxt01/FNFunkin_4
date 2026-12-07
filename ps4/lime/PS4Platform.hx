package;

import hxp.Path;
import hxp.System;
import lime.tools.AssetHelper;
import lime.tools.CPPHelper;
import lime.tools.HXProject;

class PS4Platform extends LinuxPlatform
{
	public function new(command:String, project:HXProject, targetFlags:Map<String, String>)
	{
		super(command, project, targetFlags);
		targetDirectory = Path.combine(project.app.path, "ps4");
		project.haxedefs.set("toolchain", "ps4");
		project.haxedefs.set("HXCPP_X86_64", "1");
		project.haxedefs.set("HXCPP_M64", "1");
		project.haxedefs.set("linux", "1");
		project.haxedefs.set("HX_LINUX", "1");
		project.haxedefs.set("PS4", "1");
		project.haxedefs.set("OO_PS4_TOOLCHAIN", Sys.getEnv("OO_PS4_TOOLCHAIN"));
		project.haxedefs.set("NATIVE_DIR", Sys.getEnv("PS4_WORKSPACE") + "/ps4/haxe/native");
		project.haxedefs.set("LIME_SDL", "0");
		project.haxedefs.set("LIME_SDL_IMAGE", "0");
		project.haxedefs.set("LIME_OPENGL_GLES2", "1");
		project.haxedefs.set("LIME_GLAD", "1");
	}

	public override function build():Void
	{
		var hxml = targetDirectory + "/haxe/" + buildType + ".hxml";
		System.runCommand("", "haxe", [hxml]);
		if (noOutput) return;
		CPPHelper.compile(project, targetDirectory + "/obj", ["-DHXCPP_X86_64", "-DHXCPP_M64", "-DHX_LINUX"]);
	}
}
