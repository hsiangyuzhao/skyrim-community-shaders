#ifndef SURFACE_IDENTITY_HLSLI
#define SURFACE_IDENTITY_HLSLI
// The per-pixel surface identity's word (F2-D), its layout in one place for the D3D12 traces and the D3D11 readers. Made by src/Features/RayTracing/
// Shaders/SurfaceHit.hlsli SurfaceIdentityOf alone. 0: the entry was not asked at this pixel (or no pass wrote an identity this frame).
static const uint kSurfIdWorld = 1u;                // a world surface
static const uint kSurfIdCharacter = 0x80000000u;   // a character's surface: | its geometry << kSurfIdPartShift | its instance key
static const uint kSurfIdPartShift = 24u;
static const uint kSurfIdPartMax = 127u;            // geometries past it share it
static const uint kSurfIdKeyMask = 0xFFFFFFu;       // the instance key: the character's (this frame's draws: 1, 2, ...) ...
static const uint kSurfIdCarried = 0x800000u;       // ... with this bit in its carried group (Visibility.hlsli kCarriedKey)

/// Is a_id a surface of the character with key a_key (its carried group belongs to it; key 0: none)?
bool SurfIdOfCharacter(uint a_id, uint a_key)
{
	return a_key != 0u && (a_id & kSurfIdCharacter) != 0u && (a_id & (kSurfIdKeyMask ^ kSurfIdCarried)) == a_key;
}
#endif  // SURFACE_IDENTITY_HLSLI
