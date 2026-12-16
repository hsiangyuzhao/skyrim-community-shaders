#pragma once

#include <string>

/**
 * @brief (54h) Short messages drawn by Community Shaders itself at the top centre of the screen.
 *
 * Independent of the CS menu, the Performance Overlay and Skyrim's HUD: Skyrim's own notifications sit at the top left,
 * underneath the Performance Overlay window, and do not show at all without the HUD. A message is left out of every frame a
 * screenshot is taken of, and its time on screen only counts while it is drawn.
 */
namespace Util::OnScreenMessage
{
	enum class Kind
	{
		Progress,  ///< replaced by the next message
		Done,
		Error  ///< stays longer
	};

	/// Any thread. Also written to the log.
	void Show(std::string a_text, Kind a_kind = Kind::Done);

	/// Any thread. Takes every message off the screen (before a recording that contains the presented image).
	void Clear();

	/// Render thread: something to draw this frame (the overlay renderer must open an ImGui frame for it).
	bool WantsFrame();
	/// Render thread, inside an open ImGui frame.
	void Draw();
}
