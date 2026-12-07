package;

import hxp.Haxelib;
import hxp.Path;
import hxp.System;
import lime.tools.CPPHelper;
import lime.tools.HXProject;

class PS4Platform extends LinuxPlatform
{
	public function new(command:String, _project:HXProject, targetFlags:Map<String, String>)
	{
		super(command, _project, targetFlags);

		// LinuxPlatform's constructor replaces its project with a merged copy,
		// so the haxedefs below must go on the inherited field, not on the
		// argument passed to super().
		targetDirectory = Path.combine(project.app.path, "ps4");

		// The native Lime sources are compiled into the application, so the
		// hxcpp build needs an absolute path to the patched Lime checkout.
		var limeProject = Sys.getEnv("PS4_LIME_PROJECT");
		if (limeProject == null || limeProject == "")
		{
			limeProject = Haxelib.getPath(new Haxelib("lime"), true, true);
		}

		var workspace = Sys.getEnv("PS4_WORKSPACE");
		if (workspace == null || workspace == "")
		{
			workspace = Sys.getCwd();
		}

		project.haxedefs.set("toolchain", "ps4");
		project.haxedefs.set("HXCPP_X86_64", "1");
		project.haxedefs.set("HXCPP_M64", "1");
		project.haxedefs.set("linux", "1");
		project.haxedefs.set("HX_LINUX", "1");
		project.haxedefs.set("PS4", "1");
		project.haxedefs.set("ps4", "1");
		project.haxedefs.set("OO_PS4_TOOLCHAIN", Sys.getEnv("OO_PS4_TOOLCHAIN"));
		project.haxedefs.set("PS4_WORKSPACE", workspace);
		project.haxedefs.set("NATIVE_DIR", Path.combine(workspace, "ps4/haxe/native"));
		project.haxedefs.set("PS4_LIME_PROJECT", limeProject);
		project.haxedefs.set("NATIVE_TOOLKIT_PATH", Path.combine(limeProject, "project/lib"));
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
