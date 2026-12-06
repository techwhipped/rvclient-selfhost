// HolidayProps.h - the holiday ribbons and lights on the island's swingable lampposts, speaker poles and trees.
//
// Rumbleverse's winter event wrapped them in ribbons and fairy lights, but the shipped game cannot show them any
// more: the swingable blueprints (Environments/_S2/Generic/Blueprints/Swingables) still list the parts
// (Event_Wrapping_Ribbons_0N, Event_Wrapping_Lights_0N) while their component templates were cooked out, so no
// switch brings them back. The meshes were modelled in place around each pole and trunk, so this adds them back
// at the object's own origin, without collision - looks only. Wreaths on the poles had their own placement in
// the stripped data and are left out.
#pragma once

namespace HolidayProps
{
	// The server's holiday decorations are on for this world (StatsOverlay::PinHolidayDecorations).
	void Enable();

	// After BP_InGameHUD_C::ReceiveDrawHUD (game thread): every few seconds, decorates swingables that have
	// streamed in since the last pass.
	void Tick();
}
