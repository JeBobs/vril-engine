/*
Copyright (C) 2000 Jack Palevich.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
*/

// fakeglx.cpp - Uses Direct3D to implement a subset of OpenGL.

#include "stdio.h"
#include "fakeglx.h"

// Boot log lives in the C side; fakeglx is the only C++ TU here.
extern "C" void Sys_BootLog (char *fmt, ...);

// Called from SwapBuffers between EndScene and Present - the only point where
// the finished frame is still the current render target. Set via
// d3dSetCaptureHook so fakeglx keeps no dependency on the remote code.
static void (*gpFakeGLCaptureHook)(void) = 0;

extern "C" void d3dSetCaptureHook (void (*hook)(void))
{
	gpFakeGLCaptureHook = hook;
}

// TODO: Fix this warning instead of disableing it
#pragma warning( disable : 4244 )
#pragma warning( disable : 4820 )
#pragma warning( disable : 4273 )

#define     D3D_OVERLOADS
#define     RELEASENULL(object) if (object) {object->Release();}

#include "xgraphics.h"

//#define PROFILE
#ifdef PROFILE
#pragma pack(push, 8)       // Make sure structure packing is set properly
#include <d3d8perf.h>
#pragma pack(pop)
#endif

// Some DX7 helper functions that we're still using with DX8
#ifdef D3DRGBA
#undef D3DRGBA
#endif
#define D3DRGBA                                 D3DCOLOR_COLORVALUE

#define D3DRGB(_r,_g,_b)                        D3DCOLOR_COLORVALUE(_r,_g,_b,1.f)

#define RGBA_MAKE                               D3DCOLOR_RGBA

#define TEXTURE0_SGIS							0x835E
#define TEXTURE1_SGIS							0x835F
#define D3D_TEXTURE_MAXANISOTROPY				0xf70001

void LocalDebugBreak()
{
	// Not needed atm
	//DebugBreak();
}

// Globals
bool g_force16bitTextures = true;

// See SetGLRenderState. Off by default; d3dSetDisableAlphaTest flips it.
bool g_disableAlphaTest = false;

// Cull override, see SetGLRenderState. 0 = use the GL translation.
int g_cullModeOverride = 0;

// Per-frame draw accounting, reported from SwapBuffers.
unsigned g_drawCalls = 0, g_drawPrims = 0, g_drawFails = 0;
unsigned g_lastDrawCalls = 0, g_lastDrawPrims = 0, g_lastDrawFails = 0;
float g_firstWorld[16], g_firstView[16], g_firstProj[16];

// Bounded so the 16 KB boot log is not flooded; the first few binds settle it.
static int sBindLog = 0;
DWORD gWidth = 640;
DWORD gHeight = 480;
int bytes = 4;

//0 = interlaced 480i
//1 = progressive ("HD") 480p, 720p, depends on dashboard settings
int gVideoMode = 0;

class FakeGL;
static FakeGL* gFakeGL;

class TextureEntry
{
public:
	TextureEntry()
	{
		m_id = 0;
		m_mipMap = 0;
		m_format = D3DFMT_UNKNOWN;
		m_internalFormat = 0;

		m_glTexParameter2DMinFilter = GL_LINEAR_MIPMAP_LINEAR;	// Set up trilinear filtering
		m_glTexParameter2DMagFilter = GL_LINEAR;
		m_glTexParameter2DWrapS = GL_CLAMP;						// FakeGL 2009 sets it to WRAP -> CLAMP
		m_glTexParameter2DWrapT = GL_CLAMP;
		m_maxAnisotropy = 4.0;									// We also can bump up the anisotropy level to make things look nicer
	}
	~TextureEntry()
	{
	}

	void Release()
	{
		RELEASENULL(m_mipMap);
	}

	GLuint m_id;
	IDirect3DTexture8* m_mipMap;
	D3DFORMAT m_format;
	GLint m_internalFormat;

	GLint m_glTexParameter2DMinFilter;
	GLint m_glTexParameter2DMagFilter;
	GLint m_glTexParameter2DWrapS;
	GLint m_glTexParameter2DWrapT;
	float m_maxAnisotropy;
};


#define TASIZE 2000

class TextureTable 
{
public:
	TextureTable()
	{
		m_count = 0;
		m_size = 0;
		m_textures = 0;
		m_currentTexture = 0;
		m_currentID = 0;
		BindTexture(0);
	}
	~TextureTable()
	{
		DWORD i;
		for(i = 0; i < m_count; i++) 
		{
			m_textures[i].Release();

		}
		for(i = 0; i < TASIZE; i++) 
		{
			m_textureArray[i].Release();
		}

		delete [] m_textures;
	}

	void BindTexture(GLuint id)
	{
		TextureEntry* oldEntry = m_currentTexture;
		m_currentID = id;

		if ( id < TASIZE )
		{
			m_currentTexture = m_textureArray + id;
			if ( m_currentTexture->m_id )
			{
				return;
			}
		}
		else 
		{
			// Check overflow table.
			// Really ought to be a hash table.
			for(DWORD i = 0; i < m_count; i++)
			{
				if ( id == m_textures[i].m_id ) 
				{
					m_currentTexture =  m_textures + i;
					return;
				}
			}
			// It's a new ID.
			//
			// snapshot the inherited entry by value first. m_currentTexture can
			// point into m_textures, which the growth below frees, leaving
			// oldEntry dangling for the copy at the bottom. re-reading
			// m_currentTexture afterwards doesn't help - same stale pointer.
			// only bites once the overflow table actually grows, which is why
			// the menu was fine and loading a world faulted every time
			TextureEntry inherited;
			const bool haveInherited = (oldEntry != NULL);

			if ( haveInherited )
			{
				inherited = *oldEntry;
			}

			// Ensure space in the table
			if ( m_count >= m_size )
			{
				int newSize = m_size * 2 + 10;
				TextureEntry* newTextures = new TextureEntry[newSize];
				for(DWORD i = 0; i < m_count; i++ )
				{
					newTextures[i] = m_textures[i];
				}
				delete[] m_textures;
				m_textures = newTextures;
				m_size = newSize;
			}

			// Put new entry in table
			m_currentTexture = m_textures + m_count;
			m_count++;

			if ( haveInherited )
			{
				*m_currentTexture = inherited;
			}

			m_currentTexture->m_id = id;
			m_currentTexture->m_mipMap = NULL;
			return;
		}
		if ( oldEntry )
		{
			*m_currentTexture = *oldEntry;
		}
		m_currentTexture->m_id = id;
		m_currentTexture->m_mipMap = NULL;		
	}

	int GetCurrentID() 
	{
		return m_currentID;
	}

	TextureEntry* GetCurrentEntry() 
	{
		return m_currentTexture;
	}

	TextureEntry* GetEntry(GLuint id)
	{
		if ( m_currentID == id && m_currentTexture ) 
		{
			return m_currentTexture;
		}
		if ( id < TASIZE ) 
		{
			return &m_textureArray[id];
		}
		else 
		{
			// Check overflow table.
			// Really ought to be a hash table.
			for(DWORD i = 0; i < m_count; i++)
			{
				if ( id == m_textures[i].m_id )
				{
					return  &m_textures[i];
				}
			}
		}
		return 0;
	}

	IDirect3DTexture8*  GetMipMap()
	{
		if ( m_currentTexture )
		{
			return m_currentTexture->m_mipMap;
		}
		return 0;
	}

	IDirect3DTexture8*  GetMipMap(int id)
	{
		TextureEntry* entry = GetEntry(id);
		if ( entry ) 
		{
			return entry->m_mipMap;
		}
		return 0;
	}

	D3DFORMAT GetSurfaceFormat()
	{
		if ( m_currentTexture ) 
		{
			return m_currentTexture->m_format;
		}
		return D3DFMT_UNKNOWN;
	}

	void SetTexture(IDirect3DTexture8* mipMap, D3DFORMAT d3dFormat, GLint internalFormat)
	{
		if ( !m_currentTexture )
		{
			BindTexture(0);
		}
		RELEASENULL ( m_currentTexture->m_mipMap );
		m_currentTexture->m_mipMap = mipMap;
		m_currentTexture->m_format = d3dFormat;
		m_currentTexture->m_internalFormat = internalFormat;
	}

	GLint GetInternalFormat() 
	{
		if ( m_currentTexture ) 
		{
			return m_currentTexture->m_internalFormat;
		}
		return 0;
	}
private:
	GLuint m_currentID;
	DWORD m_count;
	DWORD m_size;
	TextureEntry m_textureArray[TASIZE];	// IDs 0..TASIZE-1
	TextureEntry* m_textures;				// Overflow

	TextureEntry* m_currentTexture;
};

// was a no-op macro. out of range values don't just look wrong here, they wrap:
// D3DCOLOR_COLORVALUE is (DWORD)(x * 255.f) and D3DCOLOR_ARGB masks with 0xff,
// so 1.0039 (lightcolor 256/255, what EF_FULLBRIGHT sets) gives 256 & 0xff == 0.
// that was the black perk machines. GL clamps, so clamp.
static inline float Clamp(float x)
{
	if ( x < 0.0f )
		return 0.0f;
	if ( x > 1.0f )
		return 1.0f;
	return x;
}

static D3DBLEND GLToDXSBlend(GLenum glBlend)
{
	D3DBLEND result = D3DBLEND_ONE;
	switch ( glBlend ) 
	{
		case GL_ZERO: result = D3DBLEND_ZERO; break;
		case GL_ONE: result = D3DBLEND_ONE; break;
		case GL_DST_COLOR: result = D3DBLEND_DESTCOLOR; break;
		case GL_ONE_MINUS_DST_COLOR: result = D3DBLEND_INVDESTCOLOR; break;
		case GL_SRC_ALPHA: result = D3DBLEND_SRCALPHA; break;
		case GL_ONE_MINUS_SRC_ALPHA: result = D3DBLEND_INVSRCALPHA; break;
		case GL_DST_ALPHA: result = D3DBLEND_DESTALPHA; break;
		case GL_ONE_MINUS_DST_ALPHA: result = D3DBLEND_INVDESTALPHA; break;
		case GL_SRC_ALPHA_SATURATE: result = D3DBLEND_SRCALPHASAT; break;
		default: LocalDebugBreak(); break;
	}
	return result;
}

static D3DBLEND GLToDXDBlend(GLenum glBlend)
{
	D3DBLEND result = D3DBLEND_ONE;
	switch ( glBlend )
	{
		case GL_ZERO: result = D3DBLEND_ZERO; break;
		case GL_ONE: result = D3DBLEND_ONE; break;
		case GL_SRC_COLOR: result = D3DBLEND_SRCCOLOR; break;
		case GL_ONE_MINUS_SRC_COLOR: result = D3DBLEND_INVSRCCOLOR; break;
		case GL_SRC_ALPHA: result = D3DBLEND_SRCALPHA; break;
		case GL_ONE_MINUS_SRC_ALPHA: result = D3DBLEND_INVSRCALPHA; break;
		case GL_DST_ALPHA: result = D3DBLEND_DESTALPHA; break;
		case GL_ONE_MINUS_DST_ALPHA: result = D3DBLEND_INVDESTALPHA; break;
		default: LocalDebugBreak(); break;
	}
	return result;
}

static D3DCMPFUNC GLToDXCompare(GLenum func)
{
	D3DCMPFUNC result = D3DCMP_ALWAYS;
	switch ( func ) 
	{
		case GL_NEVER: result = D3DCMP_NEVER; break;
		case GL_LESS: result = D3DCMP_LESS; break;
		case GL_EQUAL: result = D3DCMP_EQUAL; break;
		case GL_LEQUAL: result = D3DCMP_LESSEQUAL; break;
		case GL_GREATER: result = D3DCMP_GREATER; break;
		case GL_NOTEQUAL: result = D3DCMP_NOTEQUAL; break;
		case GL_GEQUAL: result = D3DCMP_GREATEREQUAL; break;
		case GL_ALWAYS: result = D3DCMP_ALWAYS; break;
		default: break;
	}
	return result;
}

/*
   OpenGL                      MinFilter           MipFilter       Comments
   GL_NEAREST                  D3DTFN_POINT        D3DTFP_NONE
   GL_LINEAR                   D3DTFN_LINEAR       D3DTFP_NONE
   GL_NEAREST_MIPMAP_NEAREST   D3DTFN_POINT        D3DTFP_POINT        
   GL_LINEAR_MIPMAP_NEAREST    D3DTFN_LINEAR       D3DTFP_POINT    bilinear
   GL_NEAREST_MIPMAP_LINEAR    D3DTFN_POINT        D3DTFP_LINEAR 
   GL_LINEAR_MIPMAP_LINEAR     D3DTFN_LINEAR       D3DTFP_LINEAR   trilinear
*/

static D3DTEXTUREFILTERTYPE GLToDXMinFilter(GLint filter)
{
	D3DTEXTUREFILTERTYPE result = D3DTEXF_LINEAR;
	switch ( filter ) 
	{
		case GL_NEAREST: result = D3DTEXF_POINT; break;
		case GL_LINEAR: result = D3DTEXF_LINEAR; break;
		case GL_NEAREST_MIPMAP_NEAREST: result = D3DTEXF_POINT; break;
		case GL_LINEAR_MIPMAP_NEAREST: result = D3DTEXF_LINEAR; break;
		case GL_NEAREST_MIPMAP_LINEAR: result = D3DTEXF_POINT; break;
		case GL_LINEAR_MIPMAP_LINEAR: result = D3DTEXF_LINEAR; break;
	default:
		LocalDebugBreak();
		break;
	}
	return result;
}

static D3DTEXTUREFILTERTYPE GLToDXMipFilter(GLint filter)
{
	D3DTEXTUREFILTERTYPE result = D3DTEXF_LINEAR;
	switch ( filter ) 
	{
		case GL_NEAREST: result = D3DTEXF_NONE; break;
		case GL_LINEAR: result = D3DTEXF_NONE; break;
		case GL_NEAREST_MIPMAP_NEAREST: result = D3DTEXF_POINT; break;
		case GL_LINEAR_MIPMAP_NEAREST: result = D3DTEXF_POINT; break;
		case GL_NEAREST_MIPMAP_LINEAR: result = D3DTEXF_LINEAR; break;
		case GL_LINEAR_MIPMAP_LINEAR: result = D3DTEXF_LINEAR; break;
	default:
		LocalDebugBreak();
		break;
	}
	return result;
}

static D3DTEXTUREFILTERTYPE GLToDXMagFilter(GLint filter)
{
	D3DTEXTUREFILTERTYPE result = D3DTEXF_POINT;
	switch ( filter )
	{
		case GL_NEAREST: result = D3DTEXF_POINT; break;
		case GL_LINEAR: result = D3DTEXF_LINEAR; break;
	default:
		LocalDebugBreak();
		break;
	}
	return result;
}

static D3DTEXTUREOP GLToDXTextEnvMode(GLint mode)
{
	D3DTEXTUREOP result = D3DTOP_MODULATE;
	switch ( mode ) 
	{
		case GL_MODULATE: result = D3DTOP_MODULATE; break;
		case GL_DECAL: result = D3DTOP_SELECTARG1; break; // Fix this
		case GL_BLEND: result = D3DTOP_BLENDTEXTUREALPHA; break;
		case GL_REPLACE: result = D3DTOP_SELECTARG1; break;
		default: break;
	}
	return result;
}

#define MAXSTATES 8

class TextureStageState 
{
public:
	TextureStageState()
	{
		m_currentTexture = 0;
		m_glTextEnvMode = GL_MODULATE;
		m_glTexture2D = false;
		m_dirty = true;
	}

	bool GetDirty()
	{
		return m_dirty;
	}

	void SetDirty(bool dirty) 
	{ 
		m_dirty = dirty;
	}

	void DirtyTexture(GLuint textureID)
	{
		if ( textureID == m_currentTexture ) 
		{
			m_dirty = true;
		}
	}

	GLuint GetCurrentTexture() { return m_currentTexture; }
	void SetCurrentTexture(GLuint texture) { m_dirty = true; m_currentTexture = texture; }

	GLfloat GetTextEnvMode() { return m_glTextEnvMode; }
	void SetTextEnvMode(GLfloat mode) { m_dirty = true; m_glTextEnvMode = mode; }

	bool GetTexture2D() { return m_glTexture2D; }
	void SetTexture2D(bool texture2D) { m_dirty = true; m_glTexture2D = texture2D; }

private:
	
	GLuint m_currentTexture;
	GLfloat m_glTextEnvMode;
	bool m_glTexture2D;
	bool m_dirty;
};

class TextureState
{
public:
	TextureState()
	{
		m_currentStage = 0;
		memset(&m_stage, 0, sizeof(m_stage));
		m_dirty = false;
		m_mainBlend = false;
	}

	void SetMaxStages(int maxStages)
	{
		m_maxStages = maxStages;
		for(int i = 0; i < m_maxStages;i++)
		{
			m_stage[i].SetDirty(true);
		}
		m_dirty = true;
	}

	// Keep track of changes to texture stage state
	void SetCurrentStage(int index)
	{
		m_currentStage = index;
	}

	int GetMaxStages() { return m_maxStages; }

	bool GetDirty() { return m_dirty; }

	void DirtyTexture(int textureID)
	{
		for(int i = 0; i < m_maxStages;i++)
		{
			m_stage[i].DirtyTexture(textureID);
		}
		m_dirty = true;
	}

	void SetMainBlend(bool mainBlend)
	{
		m_mainBlend = mainBlend;
		m_stage[0].SetDirty(true);
		m_dirty = true;
	}
	
	// These methods apply to the current stage

	GLuint GetCurrentTexture() { return Get()->GetCurrentTexture(); }

	void SetCurrentTexture(GLuint texture) { m_dirty = true; Get()->SetCurrentTexture(texture); }

	GLfloat GetTextEnvMode() { return Get()->GetTextEnvMode(); }

	void SetTextEnvMode(GLfloat mode) { m_dirty = true; Get()->SetTextEnvMode(mode); }
	
	bool GetTexture2D() { return Get()->GetTexture2D(); }

	void SetTexture2D(bool texture2D) { m_dirty = true; Get()->SetTexture2D(texture2D); }

	void SetTextureStageState(IDirect3DDevice8* pD3DDev, TextureTable* textures)
	{
		if ( ! m_dirty )
		{
			return;
		}
		static bool firstTime = true;
		if ( firstTime ) 
		{
			firstTime = false;
			for(int i = 0; i < m_maxStages; i++ ) 
			{
				pD3DDev->SetTextureStageState(i, D3DTSS_TEXCOORDINDEX, i);
			}
		}

		m_dirty = false;

		for(int i = 0; i < m_maxStages; i++ )
		{
			if ( ! m_stage[i].GetDirty() ) 
			{
				continue;
			}
			m_stage[i].SetDirty(false);

			if ( m_stage[i].GetTexture2D() ) 
			{
				DWORD color1 = D3DTA_TEXTURE;
				int textEnvMode =  m_stage[i].GetTextEnvMode();
				DWORD colorOp = GLToDXTextEnvMode(textEnvMode);
				if ( i > 0 && textEnvMode == GL_BLEND ) 
				{
					// Assume we're doing multi-texture light mapping.
					// I don't think this is the right way to do this
					// but it works for D3DQuake.
					colorOp = D3DTOP_MODULATE;
					color1 |= D3DTA_COMPLEMENT;
				}
				pD3DDev->SetTextureStageState( i, D3DTSS_COLORARG1, color1);
				pD3DDev->SetTextureStageState( i, D3DTSS_COLORARG2, i == 0 ? D3DTA_DIFFUSE :  D3DTA_CURRENT);
				pD3DDev->SetTextureStageState( i, D3DTSS_COLOROP, colorOp);
				DWORD alpha1 = D3DTA_TEXTURE;
				DWORD alpha2 = D3DTA_DIFFUSE;
				DWORD alphaOp;
				alphaOp = GLToDXTextEnvMode(textEnvMode);
				if (i == 0 && m_mainBlend )
				{
					alphaOp = D3DTOP_MODULATE;	// Otherwise the console is never transparent
				}
				pD3DDev->SetTextureStageState( i, D3DTSS_ALPHAARG1, alpha1);
				pD3DDev->SetTextureStageState( i, D3DTSS_ALPHAARG2, alpha2);
				pD3DDev->SetTextureStageState( i, D3DTSS_ALPHAOP,   alphaOp);

				TextureEntry* entry = textures->GetEntry(m_stage[i].GetCurrentTexture());
				if ( entry ) 
				{
					int minFilter = entry->m_glTexParameter2DMinFilter;
					DWORD dxMinFilter = GLToDXMinFilter(minFilter);
					DWORD dxMipFilter = GLToDXMipFilter(minFilter);
					DWORD dxMagFilter = GLToDXMagFilter(entry->m_glTexParameter2DMagFilter);

					// Avoid setting anisotropic if the user doesn't request it.
					static bool bSetMaxAnisotropy = false;
					if ( entry->m_maxAnisotropy != 1.0f ) 
					{
						bSetMaxAnisotropy = true;
						if ( dxMagFilter == D3DTEXF_LINEAR) 
						{
							dxMagFilter = D3DTEXF_ANISOTROPIC;
						}
						if ( dxMinFilter == D3DTEXF_LINEAR) 
						{
							dxMinFilter = D3DTEXF_ANISOTROPIC;
						}
					}
					if ( bSetMaxAnisotropy ) 
					{
						pD3DDev->SetTextureStageState( i, D3DTSS_MAXANISOTROPY, entry->m_maxAnisotropy);
					}
					pD3DDev->SetTextureStageState( i, D3DTSS_MINFILTER, dxMinFilter );
					pD3DDev->SetTextureStageState( i, D3DTSS_MIPFILTER, dxMipFilter );
					pD3DDev->SetTextureStageState( i, D3DTSS_MAGFILTER,  dxMagFilter);
					IDirect3DTexture8* pTexture = entry->m_mipMap;

					if ( pTexture )
					{
						HRESULT hrSet = pD3DDev->SetTexture( i, pTexture);

						if ( sBindLog < 10 )
						{
							sBindLog++;
							Sys_BootLog("bind%d: stage=%d id=%d tex=%p hr=0x%08X\n",
										sBindLog, i, m_stage[i].GetCurrentTexture(),
										pTexture, (unsigned)hrSet);
						}
					}
					else if ( sBindLog < 10 )
					{
						// Was LocalDebugBreak(), which on a retail console is
						// silent - so a texture entry with no D3D texture behind
						// it looked exactly like everything working.
						sBindLog++;
						Sys_BootLog("bind%d: stage=%d id=%d NULL MIPMAP\n",
									sBindLog, i, m_stage[i].GetCurrentTexture());
					}
				}
				else if ( sBindLog < 10 )
				{
					sBindLog++;
					Sys_BootLog("bind%d: stage=%d id=%d NO ENTRY\n",
								sBindLog, i, m_stage[i].GetCurrentTexture());
				}
			}
			else
			{
				if ( sBindLog < 10 )
				{
					sBindLog++;
					Sys_BootLog("bind%d: stage=%d TEXTURE_2D DISABLED -> COLOROP_DISABLE\n",
								sBindLog, i);
				}

				pD3DDev->SetTexture( i, NULL);
				pD3DDev->SetTextureStageState( i, D3DTSS_COLORARG1, D3DTA_TEXTURE);
				pD3DDev->SetTextureStageState( i, D3DTSS_COLORARG2, i == 0 ? D3DTA_DIFFUSE :  D3DTA_CURRENT);
				pD3DDev->SetTextureStageState( i, D3DTSS_COLOROP, D3DTOP_DISABLE);
			}
		}
	}

private:
	TextureStageState* Get() 
	{
		return m_stage + m_currentStage;
	}

	bool m_dirty;
	bool m_mainBlend;
	int m_maxStages;
	int m_currentStage;
	TextureStageState m_stage[MAXSTATES];
};

// This class buffers up all the glVertex calls between
// glBegin and glEnd.

// USE_DRAWINDEXEDPRIMITIVE seems slightly faster (54 fps vs 53 fps) than USE_DRAWPRIMITIVE.
// USE_DRAWINDEXEDPRIMITIVEVB is much slower (30fps vs 54fps), at least on GeForce Win9x 3.75.

// DrawPrimitive works for DX8, the other ones don't work right yet.

#define USE_DRAWPRIMITIVE

#ifdef USE_DRAWPRIMITIVE
class OGLPrimitiveVertexBuffer 
{
public:
	OGLPrimitiveVertexBuffer()
	{
		m_drawMode = -1;
		m_size = 0;
		m_count = 0;
		m_OGLPrimitiveVertexBuffer = 0;
		m_vertexCount = 0;
		m_vertexTypeDesc = 0;
		memset(m_textureCoords, 0, sizeof(m_textureCoords));

		m_pD3DDev = 0;
		m_color = 0xff000000; // Don't know if this is correct
	}

	~OGLPrimitiveVertexBuffer()
	{
#ifdef USE_PUSHBUFFER
		RELEASENULL(m_pushBuffer);
#endif
		delete [] m_OGLPrimitiveVertexBuffer;
	}

	HRESULT Initialize(IDirect3DDevice8* pD3DDev, IDirect3D8* pD3D, bool hardwareTandL, DWORD typeDesc)
	{
		m_pD3DDev = pD3DDev;
		if (m_vertexTypeDesc != typeDesc) 
		{
			m_vertexTypeDesc = typeDesc;
			m_vertexSize = 0;
			if ( m_vertexTypeDesc & D3DFVF_XYZ ) 
			{
				m_vertexSize += 3 * sizeof(float);
			}
			if ( m_vertexTypeDesc & D3DFVF_DIFFUSE )
			{
				m_vertexSize += 4;
			}
			int textureStages = (m_vertexTypeDesc & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
			m_vertexSize += 2 * sizeof(float) * textureStages;
		}

#ifdef USE_PUSHBUFFER
		UINT pbSize = 384*1024; //Only used if RunUsingCpuCopy == false, it's overriden by SetPushBufferSize(), so right now it just sits here for reference
		HRESULT hr;
		hr = pD3DDev->CreatePushBuffer(pbSize, true, &m_pushBuffer);
		if ( FAILED(hr) ) 
			return hr;
#endif
		return S_OK;
	}

	DWORD GetVertexTypeDesc()
	{
		return m_vertexTypeDesc;
	}

	LPVOID GetOGLPrimitiveVertexBuffer()
	{
		return m_OGLPrimitiveVertexBuffer;
	}

	DWORD GetVertexCount()
	{
		return m_vertexCount;
	}

	inline void SetColor(D3DCOLOR color)
	{
		m_color = color;
	}
	
	inline void SetTextureCoord0(float u, float v)
	{
		DWORD* pCoords = (DWORD*) m_textureCoords;
		pCoords[0] = *(DWORD*)& u;
		pCoords[1] = *(DWORD*)& v;
	}

	inline void SetTextureCoord(int textStage, float u, float v)
	{
		DWORD* pCoords = (DWORD*) m_textureCoords + (textStage << 1);
		pCoords[0] = *(DWORD*)& u;
		pCoords[1] = *(DWORD*)& v;
	}

	inline void SetVertex(float x, float y, float z)
	{
		int newCount = m_count + m_vertexSize;
		if (newCount > m_size) {
			Ensure(m_vertexSize);
		}
		DWORD* pFloat = (DWORD*) (m_OGLPrimitiveVertexBuffer + m_count);
		pFloat[0] = *(DWORD*)& x;
		pFloat[1] = *(DWORD*)& y;
		pFloat[2] = *(DWORD*)& z;
		const DWORD* pCoords = (DWORD*) m_textureCoords;
		switch(m_vertexTypeDesc){
		case (D3DFVF_XYZ | D3DFVF_DIFFUSE | (1 << D3DFVF_TEXCOUNT_SHIFT)):
			pFloat[3] = m_color;
			pFloat[4] = pCoords[0];
			pFloat[5] = pCoords[1];
			break;
		case (D3DFVF_XYZ | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT)):
			pFloat[3] = m_color;
			pFloat[4] = pCoords[0];
			pFloat[5] = pCoords[1];
			pFloat[6] = pCoords[2];
			pFloat[7] = pCoords[3];
			break;
		default:
			{
				if ( m_vertexTypeDesc & D3DFVF_DIFFUSE ) 
				{
					*pFloat++ = m_color;
				}
				int textureStages = (m_vertexTypeDesc & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
				for ( int i = 0; i < textureStages; i++ )
				{
					*pFloat++ = *pCoords++;
					*pFloat++ = *pCoords++;
				}
			}
			break;
		}
		m_count = newCount;
		m_vertexCount++;

		// TO DO: Flush vertex buffer if larger than 1000 vertexes.
		// Have to do this modulo vertexes-per-primitive
	}

	// was missing a return type. This file had never actually been
	// compiled - the project it came from failed earlier, in PCH setup.
	inline bool IsMergableMode(GLenum mode)
	{
		return ( mode == m_drawMode ) && ( mode == GL_QUADS || mode == GL_TRIANGLES );
	}

	inline void Begin(GLuint drawMode)
	{
		m_drawMode = drawMode;
	}

	inline void Append(GLuint drawMode)
	{
	}

	inline void End()
	{
		if ( m_vertexCount == 0 ) // Startup
			return;

		D3DPRIMITIVETYPE dptPrimitiveType;
		switch ( m_drawMode ) 
		{
			case GL_POINTS: dptPrimitiveType = D3DPT_POINTLIST; break;
			case GL_LINES: dptPrimitiveType = D3DPT_LINELIST; break;
			case GL_LINE_STRIP: dptPrimitiveType = D3DPT_LINESTRIP; break;
			case GL_LINE_LOOP:
				dptPrimitiveType = D3DPT_LINESTRIP;
				LocalDebugBreak();  // Need to add one more point
				break;
			case GL_TRIANGLES: dptPrimitiveType = D3DPT_TRIANGLELIST; break;
			case GL_TRIANGLE_STRIP: dptPrimitiveType = D3DPT_TRIANGLESTRIP; break;
			case GL_TRIANGLE_FAN: dptPrimitiveType = D3DPT_TRIANGLEFAN; break;
			case GL_QUADS:
				if ( m_vertexCount <= 4 ) 
					dptPrimitiveType = D3DPT_TRIANGLEFAN;
				else 
				{
					dptPrimitiveType = D3DPT_TRIANGLELIST;
					ConvertQuadsToTriangles();
				}
				break;
			case GL_QUAD_STRIP:
				if ( m_vertexCount <= 4 ) 
					dptPrimitiveType = D3DPT_TRIANGLEFAN;
				else 
				{
					dptPrimitiveType = D3DPT_TRIANGLESTRIP;
					ConvertQuadStripToTriangleStrip();
				}
				break;

			case GL_POLYGON:
				dptPrimitiveType = D3DPT_TRIANGLEFAN;
				if ( m_vertexCount < 3) 
					goto exit;
				// How is this different from GL_TRIANGLE_FAN, other than
				// that polygons are planar?
				break;
			default:
				LocalDebugBreak();
				goto exit;
		}
		{
			DWORD primCount;
			switch ( dptPrimitiveType ) 
			{
				default:
				case D3DPT_TRIANGLESTRIP: primCount = m_vertexCount - 2; break;
				case D3DPT_TRIANGLEFAN: primCount = m_vertexCount - 2; break;
				case D3DPT_TRIANGLELIST: primCount = m_vertexCount / 3; break;
			}

#ifdef USE_PUSHBUFFER
			m_pD3DDev->BeginPushBuffer(m_pushBuffer);
#endif

			m_pD3DDev->SetVertexShader(m_vertexTypeDesc);
     		HRESULT hrDraw = m_pD3DDev->DrawPrimitiveUP(dptPrimitiveType, primCount, m_OGLPrimitiveVertexBuffer, m_vertexSize);

			// is geometry being submitted, and does the driver accept it? the 2D
			// menu draws through this same path and works, so this separates
			// "nothing submitted" from "submitted and transformed off-screen".
			// the transforms are snapshotted on the frame's first draw, which is
			// the world - after the frame there's only the HUD's ortho matrix
			if ( g_drawCalls == 0 )
			{
				D3DMATRIX m;
				if ( SUCCEEDED(m_pD3DDev->GetTransform(D3DTS_WORLD, &m)) )
					memcpy(g_firstWorld, &m, sizeof(m));
				if ( SUCCEEDED(m_pD3DDev->GetTransform(D3DTS_VIEW, &m)) )
					memcpy(g_firstView, &m, sizeof(m));
				if ( SUCCEEDED(m_pD3DDev->GetTransform(D3DTS_PROJECTION, &m)) )
					memcpy(g_firstProj, &m, sizeof(m));
			}

			g_drawCalls++;
			g_drawPrims += primCount;
			if ( FAILED(hrDraw) )
				g_drawFails++;

#ifdef USE_PUSHBUFFER
			m_pD3DDev->EndPushBuffer();
			m_pD3DDev->RunPushBuffer(m_pushBuffer, NULL);
#endif
		}
exit:
		m_vertexCount = 0;
		m_count = 0;
	}

private:
	void ConvertQuadsToTriangles()
	{
		int quadCount = m_vertexCount / 4;
		int addedVerticies = 2 * quadCount;
		int addedDataSize = addedVerticies * m_vertexSize;
		Ensure( addedDataSize );

		// A quad is v0, v1, v2, v3
		// The corresponding triangle pair is v0 v1 v2 , v0 v2 v3
		for(int i = quadCount-1; i >= 0; i--)
		{
			int startOfQuad = i * m_vertexSize * 4;
			int startOfTrianglePair = i * m_vertexSize * 6;
			// Copy the last two verticies of the second triangle
			memcpy(m_OGLPrimitiveVertexBuffer + startOfTrianglePair + 4 * m_vertexSize,
				m_OGLPrimitiveVertexBuffer + startOfQuad + m_vertexSize * 2, m_vertexSize * 2);
			// Copy the first vertex of the second triangle
			memcpy(m_OGLPrimitiveVertexBuffer + startOfTrianglePair + 3 * m_vertexSize,
				m_OGLPrimitiveVertexBuffer + startOfQuad, m_vertexSize);
			// Copy the first triangle
			if ( i > 0 ) 
			{
				memcpy(m_OGLPrimitiveVertexBuffer + startOfTrianglePair, m_OGLPrimitiveVertexBuffer + startOfQuad, 3 * m_vertexSize);
			}
		}
		m_count += addedDataSize;
		m_vertexCount += addedVerticies;
	}

	void ConvertQuadStripToTriangleStrip()
	{
		int vertexPairCount = m_vertexCount / 2;

		// Doesn't add any points, but does reorder the vertices.
		// Swap each pair of verticies.

		for(int i = 0; i < vertexPairCount; i++) 
		{
			int startOfPair = i * m_vertexSize * 2;
			int middleOfPair = startOfPair + m_vertexSize;
			for(int j = 0; j < m_vertexSize; j++) 
			{
				int c = m_OGLPrimitiveVertexBuffer[startOfPair + j];
				m_OGLPrimitiveVertexBuffer[startOfPair + j] = m_OGLPrimitiveVertexBuffer[middleOfPair + j];
				m_OGLPrimitiveVertexBuffer[middleOfPair + j] = c;
			}
		}
	}

	void Ensure(int size)
	{
		if (( m_count + size ) > m_size ) 
		{
			int newSize = m_size * 2;
			if ( newSize < m_count + size ) newSize = m_count + size;
			char* newVB = new char[newSize];
			if ( m_OGLPrimitiveVertexBuffer )
			{
				memcpy(newVB, m_OGLPrimitiveVertexBuffer, m_count);
			}
			delete[] m_OGLPrimitiveVertexBuffer;
			m_OGLPrimitiveVertexBuffer = newVB;
			m_size = newSize;
		}

		/*
		char buf[512];
		sprintf(buf, "Current size %d\n", m_size);
		OutputDebugString(buf);
		*/
	}

	GLuint m_drawMode;
	DWORD  m_vertexTypeDesc;
	int m_vertexSize; // in bytes

	IDirect3DDevice8* m_pD3DDev;
	char* m_OGLPrimitiveVertexBuffer;
	int m_size;  // bytes size of buffer
	int m_count; // bytes used
	DWORD m_vertexCount;
	D3DCOLOR m_color;
	float m_textureCoords[MAXSTATES*2];
	IDirect3DPushBuffer8* m_pushBuffer;
};

#endif // USE_DRAWPRIMITIVE

class FakeGL
{
private:
	IDirect3DDevice8* m_pD3DDev;
    D3DSURFACE_DESC m_d3dsdBackBuffer;   // Surface desc of the backbuffer
	LPDIRECT3D8 m_pD3D;
	
	IDirect3DTexture8* m_pPrimary;
	bool m_hardwareTandL;
	
    bool m_bD3DXReady;
	
	bool m_glRenderStateDirty;

	bool m_glAlphaStateDirty;
	GLenum m_glAlphaFunc;
	GLclampf m_glAlphaFuncRef;
	bool m_glAlphaTest;

	bool m_glBlendStateDirty;
	bool m_glBlend;
	GLenum m_glBlendFuncSFactor;
	GLenum m_glBlendFuncDFactor;

	bool m_glCullStateDirty;
	bool m_glCullFace;
	GLenum m_glCullFaceMode;
	
	bool m_glDepthStateDirty;
	bool m_glDepthTest;
	GLenum m_glDepthFunc;
	bool m_glDepthMask;

	GLclampd m_glDepthRangeNear;
	GLclampd m_glDepthRangeFar;

	GLenum m_glMatrixMode;

	GLenum m_glPolygonModeFront;
	GLenum m_glPolygonModeBack;

	bool m_glShadeModelStateDirty;
	GLenum m_glShadeModel;

	bool m_bViewPortDirty;
	GLint m_glViewPortX;
	GLint m_glViewPortY;
	GLsizei m_glViewPortWidth;
	GLsizei m_glViewPortHeight;

	TextureState m_textureState;
	TextureTable m_textures;

	// Clear state. The original code computed a clear colour in glClearColor
	// and then threw it away, so glClear always cleared to black; Vril relies
	// on the clear colour for sky and underwater fog, so it is kept now.
	D3DCOLOR m_clearColor;
	float m_clearDepth;

	// True only when the depth format carries a stencil channel. Guards the
	// D3DCLEAR_STENCIL bit - clearing stencil on a stencil-less buffer makes
	// Clear() fail outright, taking the depth clear with it. See glClear.
	bool m_depthHasStencil;

	// Fixed-function fog. Vril drives this through gl_fog.c / r_fog.c.
	bool m_fogStateDirty;
	bool m_fogEnabled;
	GLenum m_fogMode;
	float m_fogDensity;
	float m_fogStart;
	float m_fogEnd;
	float m_fogColor[4];

	// Next name handed out by glGenTextures. Starts above the fast-path array
	// so generated names never collide with ids the engine binds directly.
	GLuint m_nextTextureName;

	bool m_modelViewMatrixStateDirty;
	bool m_projectionMatrixStateDirty;
	bool m_textureMatrixStateDirty;
	bool* m_currentMatrixStateDirty; // an alias to one of the preceeding stacks

	ID3DXMatrixStack* m_modelViewMatrixStack;
	ID3DXMatrixStack* m_projectionMatrixStack;
	ID3DXMatrixStack* m_textureMatrixStack;
	ID3DXMatrixStack* m_currentMatrixStack; // an alias to one of the preceeding stacks

	bool m_viewMatrixStateDirty;
	D3DXMATRIX m_d3dViewMatrix;

	OGLPrimitiveVertexBuffer m_OGLPrimitiveVertexBuffer;

	bool m_needBeginScene;

	const char* m_vendor;
	const char* m_renderer;
	char m_version[64];
	const char* m_extensions;
	D3DADAPTER_IDENTIFIER8 m_dddi;
	DWORD m_windowHeight;

	char* m_stickyAlloc;
	DWORD m_stickyAllocSize;

	bool m_hintGenerateMipMaps;

	HRESULT ReleaseD3DX()
	{
		m_bD3DXReady = FALSE;
		return S_OK;
	}
	
	HRESULT InitD3DX()
	{
		HRESULT hr;

		if( NULL == ( m_pD3D  = Direct3DCreate8( D3D_SDK_VERSION ) ) )
        return E_FAIL;

		// Set up the structure used to create the D3DDevice.
		D3DPRESENT_PARAMETERS params; 
		ZeroMemory( &params, sizeof(params) );

		// Set up the parameters
		params.EnableAutoDepthStencil = TRUE;
		params.AutoDepthStencilFormat = D3DFMT_D16;//D3DFMT_D24S8;

		// Keep in step with the format above; D16 has no stencil.
		m_depthHasStencil = (params.AutoDepthStencilFormat == D3DFMT_D24S8) ||
							(params.AutoDepthStencilFormat == D3DFMT_LIN_D24S8);
		params.SwapEffect             = D3DSWAPEFFECT_FLIP;//D3DSWAPEFFECT_DISCARD; 
		params.BackBufferWidth        = gWidth;
		params.BackBufferHeight       = gHeight;
		// LIN_ = linear. plain D3DFMT_X8R8G8B8 here is the swizzled
		// (Morton-order) format, which displays perfectly but hands back
		// swizzled pixels when locked. remote screenshots came back as repeating
		// garbage streaks while the TV looked fine, so the bug was never in the
		// renderer at all
		params.BackBufferFormat       = D3DFMT_LIN_X8R8G8B8; //D3DFMT_X1R5G5B5 -> saves 2 MBytes;
		//params.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
		params.FullScreen_RefreshRateInHz = 60;

#define USE_PUSHBUFFER
#ifdef USE_PUSHBUFFER
		// Set push buffer size -> Only used if parameter RunUsingCpuCopy == true (final size / kickoff size must be greater than 4!)
		// The docs suggest RunUsingCpuCopy to be true if we are using a small buffer (to avoid overhead)
		// This is why we set the push buffer size here (512 kbytes is too low by the way)
		hr = m_pD3D->SetPushBufferSize(/*1536*/768*1024, 128*1024);
		if( FAILED(hr) )
			return hr;
#endif
		// Now check if player is a PAL 60 user
		DWORD videoFlags = XGetVideoFlags();

		if(XGetVideoStandard() == XC_VIDEO_STANDARD_PAL_I)
		{
			if(videoFlags & XC_VIDEO_FLAGS_PAL_60Hz)		// PAL 60 user
				params.FullScreen_RefreshRateInHz = 60;
			else
				params.FullScreen_RefreshRateInHz = 50;
		}

		// Use progressive mode if possible
		if(XGetAVPack() == XC_AV_PACK_HDTV && gVideoMode > 0)
		{
			if(videoFlags & XC_VIDEO_FLAGS_HDTV_1080i && gWidth == 1920 && gHeight == 1080)
			{
				// 1080i, since there is no 1080p on this hardware. it used to be
				// commented out as "out of memory very likely" and that is fair:
				// at 10 bytes per pixel the surfaces alone are ~20 MB of 64,
				// before the hunk or a single texture. enabled because the
				// fallback loop below makes a failure recoverable
				params.Flags = D3DPRESENTFLAG_INTERLACED | D3DPRESENTFLAG_WIDESCREEN;
			}
			else if(videoFlags & XC_VIDEO_FLAGS_HDTV_720p && gWidth == 1280 && gHeight == 720)
			{
				params.Flags = D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN;
			}
			else if(videoFlags & XC_VIDEO_FLAGS_HDTV_480p && gWidth == 640 && gHeight == 480)
			{
				params.Flags = D3DPRESENTFLAG_PROGRESSIVE;
			}
			else if(videoFlags & XC_VIDEO_FLAGS_HDTV_480p)
			{
				// Force valid resolution and at least try progressive mode
				gWidth = 640;
				gHeight = 480;
				params.Flags = D3DPRESENTFLAG_PROGRESSIVE;
			}
			else
			{
				// Something went wrong, fall back
				gVideoMode = 0;
			}
		}
		else // No component cables detected
		{
			// Fallback to standard setup (480i)
			params.BackBufferWidth = gWidth = 640;
			params.BackBufferHeight = gHeight = 480;
			params.Flags = D3DPRESENTFLAG_INTERLACED;
		}

		// step down if the mode won't fit. a video mode is the one setting that
		// can lock a player out entirely - no device means no renderer, so no
		// menu, so no way to pick a mode that would have worked. 640x480 always
		// works, so falling all the way there still leaves a playable game
		{
			static const struct { DWORD w, h; } modes[] = {
				{ 1920, 1080 },
				{ 1280, 720 },
				{ 640, 480 },
			};

			int	start = 0;
			int	i;

			// Find where the requested mode sits in the ladder so the retries
			// only ever go downward from it.
			for (i = 0; i < 3; i++)
			{
				if (params.BackBufferWidth >= modes[i].w)
				{
					start = i;
					break;
				}
				start = i;
			}

			hr = E_FAIL;

			for (i = start; i < 3; i++)
			{
				params.BackBufferWidth  = modes[i].w;
				params.BackBufferHeight = modes[i].h;

				// The presentation flags describe the mode, so they have to come
				// down with it. Anything below 720 is a standard-definition mode
				// and must not claim to be widescreen or progressive.
				if (modes[i].w == 1920)
					params.Flags = D3DPRESENTFLAG_INTERLACED | D3DPRESENTFLAG_WIDESCREEN;
				else if (modes[i].w == 1280)
					params.Flags = D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN;
				else if (videoFlags & XC_VIDEO_FLAGS_HDTV_480p)
					params.Flags = D3DPRESENTFLAG_PROGRESSIVE;
				else
					params.Flags = D3DPRESENTFLAG_INTERLACED;

				hr = m_pD3D->CreateDevice( 0, D3DDEVTYPE_HAL, NULL,
										   D3DCREATE_HARDWARE_VERTEXPROCESSING,
										   &params, &m_pD3DDev );
				if( SUCCEEDED(hr) )
				{
					gWidth  = (int)modes[i].w;
					gHeight = (int)modes[i].h;
					break;
				}
			}

			if( FAILED(hr) )
				return hr;
		}

		// Store render target surface desc
		{
			LPDIRECT3DSURFACE8 pBackBuffer;
			m_pD3DDev->GetBackBuffer( 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer );
			hr = pBackBuffer->GetDesc(&m_d3dsdBackBuffer);
			pBackBuffer->Release();
			if( FAILED(hr) )
				return hr;

			// Now that the real height is known, replace the provisional 480.
			// This is what flips GL's bottom-left viewport origin to D3D's
			// top-left, so a wrong value here misplaces every inset viewport.
			m_windowHeight = m_d3dsdBackBuffer.Height;
		}

		// Apply visual improvements
		m_pD3DDev->SetFlickerFilter(1);
		m_pD3DDev->SetSoftDisplayFilter(false);

		// We are done here
		m_bD3DXReady = TRUE;

		return hr;
	}
	
	void InterpretError(HRESULT hr)
	{
		char errStr[100];
		D3DXGetErrorString(hr, errStr, sizeof(errStr) / sizeof(errStr[0]) );
		OutputDebugString(errStr);
		LocalDebugBreak();
	}


public:
	FakeGL(/*HWND hwndMain*/)
	{
		//m_hwndMain = hwndMain;

		// Provisional: gHeight is not set until d3dSetMode runs, and the real
		// value is taken from the created back buffer in InitD3DX. It only
		// matters once a viewport is smaller than the screen - it is the
		// reference for flipping GL's bottom-left origin to D3D's top-left --
		// but a stale 480 here would misplace every inset viewport at 720p.
		m_windowHeight = 480;
		m_bD3DXReady = TRUE;

		m_pD3DDev = 0;
		m_pD3D = 0;
		m_pPrimary = 0;
		m_hardwareTandL = false;

		m_glRenderStateDirty = true;

		m_glAlphaStateDirty = true;
		m_glAlphaFunc = GL_ALWAYS;
		m_glAlphaFuncRef = 0;
		m_glAlphaTest = false;

		m_glBlendStateDirty = true;
		m_glBlend = false;
		m_glBlendFuncSFactor = GL_ONE; // Not sure this is the default
		m_glBlendFuncDFactor = GL_ZERO; // Not sure this is the default
	
		m_glCullStateDirty = true;
		m_glCullFace = false;

		m_glCullFaceMode = GL_BACK;
		
		m_glDepthStateDirty = true;
		m_glDepthTest = false;
		m_glDepthMask = true;
		m_glDepthFunc = GL_ALWAYS; // not sure if this is the default

		m_glDepthRangeNear = 0; // not sure if this is the default
		m_glDepthRangeFar = 1.0; // not sure if this is the default

		m_glMatrixMode = GL_MODELVIEW; // Not sure this is the default

		m_glPolygonModeFront = GL_FILL;
		m_glPolygonModeBack = GL_FILL;

		m_glShadeModelStateDirty = true;
		m_glShadeModel = GL_SMOOTH;

		m_bViewPortDirty = true;
		m_glViewPortX = 0;
		m_glViewPortY = 0;
							
		m_glViewPortWidth = gWidth;//640;//Marty FIXME
		m_glViewPortHeight = gHeight;//480;

		m_vendor = 0;
		m_renderer = 0;
		m_extensions = 0;

		m_hintGenerateMipMaps = true;
		
		HRESULT hr = InitD3DX();
		if ( FAILED(hr) ) 
			InterpretError(hr);
		
		hr = D3DXCreateMatrixStack(0, &m_modelViewMatrixStack);
		hr = D3DXCreateMatrixStack(0, &m_projectionMatrixStack);
		hr = D3DXCreateMatrixStack(0, &m_textureMatrixStack);
		m_currentMatrixStack = m_modelViewMatrixStack;
		m_modelViewMatrixStack->LoadIdentity(); // Not sure this is correct
		m_projectionMatrixStack->LoadIdentity();
		m_textureMatrixStack->LoadIdentity();
		m_modelViewMatrixStateDirty = true;
		m_projectionMatrixStateDirty = true;
		m_textureMatrixStateDirty = true;
		m_currentMatrixStateDirty = &m_modelViewMatrixStateDirty;
		m_viewMatrixStateDirty = true;

		D3DXMatrixIdentity(&m_d3dViewMatrix);

		m_needBeginScene = true;

		m_stickyAlloc = 0;
		m_stickyAllocSize = 0;

		m_clearColor = 0;
		m_clearDepth = 1.0f;

		m_fogStateDirty = false;
		m_fogEnabled = false;
		m_fogMode = GL_EXP;
		m_fogDensity = 1.0f;
		m_fogStart = 0.0f;
		m_fogEnd = 1.0f;
		m_fogColor[0] = m_fogColor[1] = m_fogColor[2] = m_fogColor[3] = 0.0f;

		// Above TASIZE so generated names never land in the fast-path array
		// alongside ids the engine assigns itself.
		m_nextTextureName = TASIZE + 1;

		{
			// Check for multitexture.
			D3DCAPS8 deviceCaps;
			HRESULT hr = m_pD3DDev->GetDeviceCaps(&deviceCaps);
			if ( ! FAILED(hr)) 
			{
				// Clamp texture blend stages to 2. Some cards can do eight, but that's more
				// than we need.
				int maxStages = deviceCaps.MaxTextureBlendStages;
				if ( maxStages > 2 )
				{
					maxStages = 2;
				}
				m_textureState.SetMaxStages(maxStages);

				m_hardwareTandL = (deviceCaps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT) != 0;
			}
		}

		// One-time render state initialization
		m_pD3DDev->SetRenderState( D3DRS_TEXTUREFACTOR, 0x00000000 );
		m_pD3DDev->SetRenderState( D3DRS_DITHERENABLE, 0 ); //FALSE looks worse in 16 bit mode (D3DFMT_X1R5G5B5)
		m_pD3DDev->SetRenderState( D3DRS_SPECULARENABLE, FALSE );
		m_pD3DDev->SetRenderState( D3DRS_LIGHTING, FALSE);
	}
	~FakeGL()
	{
		delete [] m_stickyAlloc;
		ReleaseD3DX();
		RELEASENULL(m_modelViewMatrixStack);
		RELEASENULL(m_projectionMatrixStack);
		RELEASENULL(m_textureMatrixStack);
	}

	void glAlphaFunc (GLenum func, GLclampf ref)
	{
		if ( m_glAlphaFunc != func || m_glAlphaFuncRef != ref )
		{
			SetRenderStateDirty();
			m_glAlphaFunc = func;
			m_glAlphaFuncRef = ref;
			m_glAlphaStateDirty = true;
		}
	}
	
	// The scene is opened lazily, and until now ONLY glBegin did it. Anything
	// else that touches the device before the frame's first primitive - a
	// glClear at the top of the frame, or the one at the end of GL_Init - was
	// therefore issued with no scene open, which is invalid on Xbox and hangs
	// rather than failing politely.
	void internalBeginScene()
	{
		if ( m_needBeginScene )
		{
			m_needBeginScene = false;
			HRESULT hr = m_pD3DDev->BeginScene();
			if ( FAILED(hr) )
			{
				InterpretError(hr);
			}
		}
	}

	void glBegin (GLenum mode)
	{
		internalBeginScene();

#if 0
		// statistics
		static int beginCount;
		static int stateChangeCount;
		static int primitivesCount;
		beginCount++;
		if ( m_glRenderStateDirty )
			stateChangeCount++;
		if ( m_glRenderStateDirty || ! m_OGLPrimitiveVertexBuffer.IsMergableMode(mode) )
			primitivesCount++;
#endif
		if ( m_glRenderStateDirty || ! m_OGLPrimitiveVertexBuffer.IsMergableMode(mode) ) 
		{
			internalEnd();
			SetGLRenderState();
			DWORD typeDesc;
			typeDesc = D3DFVF_XYZ | D3DFVF_DIFFUSE;
			typeDesc |= (m_textureState.GetMaxStages() << D3DFVF_TEXCOUNT_SHIFT);

			if ( typeDesc != m_OGLPrimitiveVertexBuffer.GetVertexTypeDesc()) 
			{
				m_OGLPrimitiveVertexBuffer.Initialize(m_pD3DDev, m_pD3D, m_hardwareTandL, typeDesc);
			}
			m_OGLPrimitiveVertexBuffer.Begin(mode);
		}
		else
		{
			m_OGLPrimitiveVertexBuffer.Append(mode);
		}
	}

	void glBindTexture(GLenum target, GLuint texture)
	{
		if ( target != GL_TEXTURE_2D ) 
		{
			LocalDebugBreak();
			return;
		}
		if ( m_textureState.GetCurrentTexture() != texture )
		{
			SetRenderStateDirty();
			m_textureState.SetCurrentTexture(texture);
			m_textures.BindTexture(texture);
		}
	}

	// the texture table creates entries lazily on bind, so generating
	// a name is just handing out an unused integer. We start above TASIZE's
	// fast-path range so these can never alias an id the engine picked itself.
	void glGenTextures (GLsizei n, GLuint *textures)
	{
		if ( !textures )
			return;

		for ( GLsizei i = 0; i < n; i++ )
			textures[i] = m_nextTextureName++;
	}

	void glDeleteTextures (GLsizei n, const GLuint *textures)
	{
		if ( !textures )
			return;

		for ( GLsizei i = 0; i < n; i++ )
		{
			TextureEntry* entry = m_textures.GetEntry(textures[i]);

			if ( entry )
			{
				entry->Release();		// drops the IDirect3DTexture8
				entry->m_id = 0;		// mark the slot reusable
			}
		}

		// The currently-bound texture may have just been destroyed; make the
		// next draw re-resolve it rather than using a dangling mip chain.
		SetRenderStateDirty();
	}

	// Fixed-function fog. Applied immediately rather than deferred to
	// SetGLRenderState - Vril changes fog on level load and water transitions,
	// not per-batch, so there is nothing to gain from batching it.
	void glFogf (GLenum pname, GLfloat param)
	{
		switch ( pname )
		{
		case GL_FOG_MODE:		m_fogMode = (GLenum)param; break;
		case GL_FOG_DENSITY:	m_fogDensity = param; break;
		case GL_FOG_START:		m_fogStart = param; break;
		case GL_FOG_END:		m_fogEnd = param; break;
		default:				return;
		}

		m_fogStateDirty = true;
		ApplyFogState();
	}

	void glFogi (GLenum pname, GLint param)
	{
		glFogf(pname, (GLfloat)param);
	}

	void glFogfv (GLenum pname, const GLfloat *params)
	{
		if ( !params )
			return;

		if ( pname == GL_FOG_COLOR )
		{
			m_fogColor[0] = params[0];
			m_fogColor[1] = params[1];
			m_fogColor[2] = params[2];
			m_fogColor[3] = params[3];

			m_fogStateDirty = true;
			ApplyFogState();
			return;
		}

		glFogf(pname, params[0]);
	}

	void ApplyFogState (void)
	{
		if ( !m_pD3DDev || !m_fogStateDirty )
			return;

		m_fogStateDirty = false;

		m_pD3DDev->SetRenderState( D3DRS_FOGENABLE, m_fogEnabled ? TRUE : FALSE );

		if ( !m_fogEnabled )
			return;

		m_pD3DDev->SetRenderState( D3DRS_FOGCOLOR,
			D3DRGBA(Clamp(m_fogColor[0]), Clamp(m_fogColor[1]),
					Clamp(m_fogColor[2]), Clamp(m_fogColor[3])) );

		// NV2A does table (per-pixel) fog in fixed function; vertex fog would
		// visibly band across Quake's large floor polygons.
		switch ( m_fogMode )
		{
		case GL_LINEAR:
			m_pD3DDev->SetRenderState( D3DRS_FOGTABLEMODE, D3DFOG_LINEAR );
			m_pD3DDev->SetRenderState( D3DRS_FOGSTART, *((DWORD *)(&m_fogStart)) );
			m_pD3DDev->SetRenderState( D3DRS_FOGEND,   *((DWORD *)(&m_fogEnd)) );
			break;

		case GL_EXP2:
			m_pD3DDev->SetRenderState( D3DRS_FOGTABLEMODE, D3DFOG_EXP2 );
			m_pD3DDev->SetRenderState( D3DRS_FOGDENSITY, *((DWORD *)(&m_fogDensity)) );
			break;

		case GL_EXP:
		default:
			m_pD3DDev->SetRenderState( D3DRS_FOGTABLEMODE, D3DFOG_EXP );
			m_pD3DDev->SetRenderState( D3DRS_FOGDENSITY, *((DWORD *)(&m_fogDensity)) );
			break;
		}
	}

	inline void glMTexCoord2fSGIS(GLenum target, GLfloat s, GLfloat t)
	{
		int textStage = target - TEXTURE0_SGIS;
		m_OGLPrimitiveVertexBuffer.SetTextureCoord(textStage, s, t);
	}
	
	inline void glSelectTextureSGIS(GLenum target)
	{
		int textStage = target - TEXTURE0_SGIS;
		m_textureState.SetCurrentStage(textStage);
		m_textures.BindTexture(m_textureState.GetCurrentTexture());
		// Does not, by itself, dirty the render state
	}

	void glBlendFunc (GLenum sfactor, GLenum dfactor)
	{
		if ( m_glBlendFuncSFactor != sfactor || m_glBlendFuncDFactor != dfactor ) 
		{
			SetRenderStateDirty();
			m_glBlendFuncSFactor = sfactor;
			m_glBlendFuncDFactor = dfactor;
			m_glBlendStateDirty = true;
		}
	}

	inline void glClear (GLbitfield mask)
	{
		internalEnd();

		// Clear is a device operation and needs the scene open, exactly as a
		// primitive does. Without this, a clear issued before the frame's first
		// glBegin runs outside any scene.
		internalBeginScene();

		SetGLRenderState();
		DWORD clearMask = 0;

		if ( mask & GL_COLOR_BUFFER_BIT )
			clearMask |= D3DCLEAR_TARGET;

		// stencil bit only when the depth format has one. the device is created
		// D3DFMT_D16, and Clear() with D3DCLEAR_STENCIL against a stencil-less
		// buffer fails outright - clearing nothing, depth included. the depth
		// buffer then kept frame 0 forever, so every world polygon failed the
		// z-test while the HUD, drawn with ZENABLE off, was untouched.
		//
		// still worth clearing together where it exists: a depth clear that
		// leaves stencil alone loses depth compression
		if ( mask & GL_DEPTH_BUFFER_BIT )
		{
			clearMask |= D3DCLEAR_ZBUFFER;

			if ( m_depthHasStencil )
				clearMask |= D3DCLEAR_STENCIL;
		}

		if ( (mask & GL_STENCIL_BUFFER_BIT) && m_depthHasStencil )
			clearMask |= D3DCLEAR_STENCIL;

		m_pD3DDev->Clear(0, NULL, clearMask, m_clearColor, m_clearDepth, 0 );
	}

	void glClearColor (GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha)
	{
		m_clearColor = D3DRGBA(Clamp(red), Clamp(green), Clamp(blue), Clamp(alpha));
	}

	void glClearDepth (GLclampd depth)
	{
		m_clearDepth = (float)Clamp((GLclampf)depth);
	}

	inline void glColor3f (GLfloat red, GLfloat green, GLfloat blue)
	{
		// Note: On x86 architectures this function will chew up a lot of time
		// converting floating point to integer by calling _ftol
		// unless the /QIfist flag is specified.
		m_OGLPrimitiveVertexBuffer.SetColor(D3DRGB(Clamp(red), Clamp(green), Clamp(blue)));
	}

	inline void glColor3ubv (const GLubyte *v)
	{
		m_OGLPrimitiveVertexBuffer.SetColor(RGBA_MAKE(v[0], v[1], v[2], 0xff));
	}

	inline void glColor4ubv (const GLubyte *v)
	{
		m_OGLPrimitiveVertexBuffer.SetColor(RGBA_MAKE(v[0], v[1], v[2], v[3]));
	}

	inline void glColor4f (GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
	{
		// Note: On x86 architectures this function will chew up a lot of time
		// converting floating point to integer by calling _ftol
		// unless the /QIfist flag is specified.
		m_OGLPrimitiveVertexBuffer.SetColor(D3DRGBA(Clamp(red), Clamp(green), Clamp(blue), Clamp(alpha)));
	}

	inline void glColor4fv (const GLfloat *v)
	{
		// Note: On x86 architectures this function will chew up a lot of time
		// converting floating point to integer by calling _ftol
		// unless the /QIfist flag is specified.
		m_OGLPrimitiveVertexBuffer.SetColor(D3DRGBA(Clamp(v[0]), Clamp(v[1]), Clamp(v[2]), Clamp(v[3])));
	}

	inline void glColor4ub (GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha)
	{
		m_OGLPrimitiveVertexBuffer.SetColor(RGBA_MAKE(red, green, blue, alpha));
	}

	void glCullFace (GLenum mode)
	{
		if ( m_glCullFaceMode != mode ) 
		{
			SetRenderStateDirty();
			m_glCullFaceMode = mode;
			m_glCullStateDirty = true;
		}
	}

	void glDepthFunc (GLenum func)
	{
		if ( m_glDepthFunc != func ) 
		{
			SetRenderStateDirty();
			m_glDepthFunc = func;
			m_glDepthStateDirty = true;
		}
	}

	void glDepthMask (GLboolean flag)
	{
		if ( m_glDepthMask != (flag != 0) ) 
		{
			SetRenderStateDirty();
			m_glDepthMask = flag != 0 ? true : false;
			m_glDepthStateDirty = true;
		}
	}

	void glDepthRange (GLclampd zNear, GLclampd zFar)
	{
		if ( m_glDepthRangeNear != zNear || m_glDepthRangeFar != zFar ) 
		{
			SetRenderStateDirty();
			m_glDepthRangeNear = zNear;
			m_glDepthRangeFar = zFar;
			m_bViewPortDirty = true;
		}
	}

	void glDisable (GLenum cap)
	{
		glEnableDisableSet(cap, false);
	}

	void glDrawBuffer (GLenum /* mode */)
	{
		// Do nothing. (Can DirectX render to the front buffer at all?)
	}

	void glEnable (GLenum cap)
	{
		glEnableDisableSet(cap, true); 
	}

	void glEnableDisableSet(GLenum cap, bool value)
	{
		switch ( cap ) 
		{
		case GL_ALPHA_TEST:
			if ( m_glAlphaTest != value ) 
			{
				SetRenderStateDirty();
				m_glAlphaTest = value;
				m_glAlphaStateDirty = true;
			}
			break;
		case GL_BLEND:
			if ( m_glBlend != value )
			{
				SetRenderStateDirty();
				m_textureState.SetMainBlend(value); 
				m_glBlend = value;
				m_glBlendStateDirty = true;
			}
			break;
		case GL_CULL_FACE:
			if ( m_glCullFace != value )
			{
				SetRenderStateDirty();
				m_glCullFace = value;
				m_glCullStateDirty = true;
			}
			break;
		// fog toggle. The glFog* setters store the parameters; this
		// is what actually turns D3DRS_FOGENABLE on and off.
		case GL_FOG:
			if ( m_fogEnabled != value )
			{
				m_fogEnabled = value;
				m_fogStateDirty = true;
				ApplyFogState();
			}
			break;
		case GL_DEPTH_TEST:
			if ( m_glDepthTest != value ) 
			{
				SetRenderStateDirty();
				m_glDepthTest = value;
				m_glDepthStateDirty = true;
			}
		break;
		case GL_TEXTURE_2D:
			if ( m_textureState.GetTexture2D() != value )
			{
				SetRenderStateDirty();
				m_textureState.SetTexture2D(value);
			}
			break;
		default:
			LocalDebugBreak();
			break;
		}
	}

	void glEnd (void)
	{
		// internalEnd();
	}

	void internalEnd()
	{
		m_OGLPrimitiveVertexBuffer.End();
	}

	void glFinish (void)
	{
		// To Do: This is supposed to flush all pending commands
		internalEnd();
	}
	
	void glFrustum (GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar)
	{
		SetRenderStateDirty();
		D3DXMATRIX m;
		// Note that D3D takes top, bottom arguments in opposite order
		D3DXMatrixPerspectiveOffCenterRH(&m, left, right, bottom, top, zNear, zFar);
		m_currentMatrixStack->MultMatrixLocal(&m);
		*m_currentMatrixStateDirty = true;
	}

	void glGetFloatv (GLenum pname, GLfloat *params)
	{
		switch(pname)
		{
		case GL_MODELVIEW_MATRIX:
			memcpy(params,m_modelViewMatrixStack->GetTop(), sizeof(D3DMATRIX));
			break;
		default:
			LocalDebugBreak();
			break;
		}
	}

	const GLubyte * glGetString (GLenum name)
	{
		const char* result = "";
		EnsureDriverInfo();
		switch ( name )
		{
		case GL_VENDOR:
			result = m_vendor;
			break;
		case GL_RENDERER:
			result = m_renderer;
			break;
		case GL_VERSION:
			result = m_version;
			break;
		case GL_EXTENSIONS:
			result = m_extensions;
			break;
		default:
			break;
		}
		return (const GLubyte *) result;
	}

	void glHint (GLenum /* target */, GLenum /* mode */)
	{
		LocalDebugBreak();
	}

	GLboolean glIsEnabled(GLenum cap)
	{
		switch(cap)
		{
		case GL_ALPHA_TEST:
			return  m_glAlphaFunc != GL_ALWAYS;
		default:
			return FALSE;
		}
	}

	void glLoadIdentity (void)
	{
		SetRenderStateDirty();
		m_currentMatrixStack->LoadIdentity();
		*m_currentMatrixStateDirty = true;
	}

	void glLoadMatrixf (const GLfloat *m)
	{
		SetRenderStateDirty();
		m_currentMatrixStack->LoadMatrix((D3DXMATRIX*) m);
		*m_currentMatrixStateDirty = true;
	}

	void glMatrixMode (GLenum mode)
	{
		m_glMatrixMode = mode;
		switch ( mode ) 
		{
		case GL_MODELVIEW:
			m_currentMatrixStack = m_modelViewMatrixStack;
			m_currentMatrixStateDirty = &m_modelViewMatrixStateDirty;
			break;
		case GL_PROJECTION:
			m_currentMatrixStack = m_projectionMatrixStack;
			m_currentMatrixStateDirty = &m_projectionMatrixStateDirty;
			break;
		case GL_TEXTURE:
			m_currentMatrixStack = m_textureMatrixStack;
			m_currentMatrixStateDirty = &m_textureMatrixStateDirty;
			break;
		default:
			LocalDebugBreak();
			break;
		}
	}

	void glOrtho (GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar)
	{
		SetRenderStateDirty();
		D3DXMATRIX m;
		D3DXMatrixOrthoOffCenterRH(&m, left, right, top, bottom, zNear, zFar);
		m_currentMatrixStack->MultMatrixLocal(&m);
		*m_currentMatrixStateDirty = true;
	}

	void glPolygonMode (GLenum face, GLenum mode)
	{
		SetRenderStateDirty();
		switch ( face )
		{
		case GL_FRONT:
			m_glPolygonModeFront = mode;
			break;
		case GL_BACK:
			m_glPolygonModeBack = mode;
			break;
		case GL_FRONT_AND_BACK:
			m_glPolygonModeFront = mode;
			m_glPolygonModeBack = mode;
			break;
		default:
			LocalDebugBreak();
			break;
		}
	}

	void glPopMatrix (void)
	{
		SetRenderStateDirty();
		m_currentMatrixStack->Pop();
		*m_currentMatrixStateDirty = true;
	}

	void glPushMatrix (void)
	{
		m_currentMatrixStack->Push();
		// Doesn't dirty matrix state
	}

	void glReadBuffer (GLenum /* mode */)
	{
		// Not that we allow reading from various buffers anyway.
	}

	// was a no-op: the original left the body #if 0'd rather than port
	// DDSURFACEDESC2 to DX8, so every caller got back uninitialised memory.
	// returns bottom-up rows, which is what glReadPixels specifies and, handily,
	// also what a BMP wants
	void glReadPixels (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *pixels)
	{
		if ( format != GL_RGB || type != GL_UNSIGNED_BYTE)
		{
			LocalDebugBreak();
			return;
		}
		if ( !pixels || width <= 0 || height <= 0 || !m_pD3DDev )
			return;

		internalEnd();

		// the GPU runs well behind the CPU, and EndScene only closes the scene -
		// it says nothing about the render target being written. locking there
		// samples a half-drawn surface, which is what the first captures showed:
		// mostly black with bands where a few tiles had landed, varying per
		// frame so it looked plausibly like real rendering. drain the pipeline
		// first; a screenshot is a debug path and can afford the stall
		m_pD3DDev->KickPushBuffer();
		m_pD3DDev->BlockUntilIdle();

		// GetBackBuffer(-1) hands back the surface being scanned out, i.e. what
		// is actually on the TV. GetRenderTarget is the obvious choice and is
		// wrong here - captures from it came back 99.6% zero regardless of
		// scene, format, pitch, GPU sync or timing. whatever this presents from,
		// it isn't the surface that call returns
		D3DSurface* pSurf = NULL;

		if ( FAILED(m_pD3DDev->GetBackBuffer(-1, D3DBACKBUFFER_TYPE_MONO, &pSurf)) || !pSurf )
		{
			if ( FAILED(m_pD3DDev->GetRenderTarget(&pSurf)) || !pSurf )
				return;
		}

		D3DSURFACE_DESC desc;
		D3DLOCKED_RECT  lr;

		if ( FAILED(pSurf->GetDesc(&desc)) )
		{
			RELEASENULL(pSurf);
			return;
		}

		// One-shot: say what we actually got, rather than what the present
		// params asked for. Two rounds were spent assuming the back buffer
		// format matched the request.
		static bool sbLoggedFormat = false;
		if ( !sbLoggedFormat )
		{
			sbLoggedFormat = true;
			Sys_BootLog("glReadPixels: %ux%u fmt=0x%08X linear=%d (LIN_X8=0x%08X)\n",
						desc.Width, desc.Height, (unsigned)desc.Format,
						D3DFormatIsLinear(desc.Format) ? 1 : 0,
						(unsigned)D3DFMT_LIN_X8R8G8B8);
		}

		// Belt and braces for the swizzle problem the LIN_ back buffer above
		// solves: if this surface is NOT linear for any reason, locking it would
		// yield Morton-ordered pixels and a garbled capture. Blit through a
		// linear image surface instead of silently returning nonsense.
		D3DSurface* pLinear = NULL;

		if ( desc.Format != D3DFMT_LIN_X8R8G8B8 && desc.Format != D3DFMT_LIN_A8R8G8B8 )
		{
			if ( SUCCEEDED(m_pD3DDev->CreateImageSurface(desc.Width, desc.Height,
														 D3DFMT_LIN_X8R8G8B8, &pLinear))
				 && pLinear
				 && SUCCEEDED(m_pD3DDev->CopyRects(pSurf, NULL, 0, pLinear, NULL)) )
			{
				RELEASENULL(pSurf);
				pSurf = pLinear;
				pLinear = NULL;

				if ( FAILED(pSurf->GetDesc(&desc)) )
				{
					RELEASENULL(pSurf);
					return;
				}
			}
			else
			{
				RELEASENULL(pLinear);
				// Fall through and read it anyway - a swizzled capture is more
				// use than none, and the format check below still applies.
			}
		}

		if ( FAILED(pSurf->LockRect(&lr, NULL, D3DLOCK_READONLY)) )
		{
			RELEASENULL(pSurf);
			return;
		}

		// The Xbox back buffer is 32-bit X8R8G8B8 (see d3dSetMode); handle the
		// 16-bit modes too so a forced-16bpp build still captures.
		static bool sbLoggedPitch = false;
		if ( !sbLoggedPitch )
		{
			sbLoggedPitch = true;
			Sys_BootLog("glReadPixels: locked pitch %d\n", (int)lr.Pitch);
		}

		const BYTE* pBase = static_cast<const BYTE*>(lr.pBits);
		BYTE* pOut = static_cast<BYTE*>(pixels);

		for ( GLsizei row = 0; row < height; ++row )
		{
			// GL's origin is bottom-left, D3D's is top-left.
			int srcY = static_cast<int>(desc.Height) - 1 - (y + row);
			if ( srcY < 0 || srcY >= static_cast<int>(desc.Height) )
			{
				memset(pOut + row * width * 3, 0, width * 3);
				continue;
			}

			const BYTE* pSrcRow = pBase + srcY * lr.Pitch;
			BYTE*       pDstRow = pOut + row * width * 3;

			for ( GLsizei col = 0; col < width; ++col )
			{
				int srcX = x + col;
				if ( srcX < 0 || srcX >= static_cast<int>(desc.Width) )
				{
					pDstRow[col * 3 + 0] = 0;
					pDstRow[col * 3 + 1] = 0;
					pDstRow[col * 3 + 2] = 0;
					continue;
				}

				BYTE r, g, b;

				if ( desc.Format == D3DFMT_R5G6B5 || desc.Format == D3DFMT_LIN_R5G6B5 )
				{
					WORD p = *reinterpret_cast<const WORD*>(pSrcRow + srcX * 2);
					r = static_cast<BYTE>(((p >> 11) & 0x1F) << 3);
					g = static_cast<BYTE>(((p >>  5) & 0x3F) << 2);
					b = static_cast<BYTE>(( p        & 0x1F) << 3);
				}
				else
				{
					// X8R8G8B8 / A8R8G8B8, stored BGRA little-endian.
					const BYTE* p = pSrcRow + srcX * 4;
					b = p[0];
					g = p[1];
					r = p[2];
				}

				pDstRow[col * 3 + 0] = r;
				pDstRow[col * 3 + 1] = g;
				pDstRow[col * 3 + 2] = b;
			}
		}

		pSurf->UnlockRect();
		RELEASENULL(pSurf);
	}

	static WORD GetNumberOfBits( DWORD dwMask )
	{
		WORD wBits = 0;
		while( dwMask )
		{
			dwMask = dwMask & ( dwMask - 1 );  
			wBits++;
		}
		return wBits;
	}

	static WORD GetShift( DWORD dwMask )
	{
		for(WORD i = 0; i < 32; i++ ) {
			if ( (1 << i) & dwMask ) {
				return i;
			}
		}
		return 0; // no bits in mask.
	}

	// Extract the bits and replicate out to an eight bit value
	static DWORD ExtractAndNormalize(DWORD rgba, DWORD shift, DWORD bits, DWORD mask){
		DWORD v = (rgba & mask) >> shift;
		// Assume bits >= 4
		v = (v | (v << bits));
		v = v >> (bits*2 - 8);
		return v;
	}

#if 0 // Temporarily disable
	void CopyBitsToRGB(void* pixels, DWORD sx, DWORD sy, DWORD width, DWORD height, LPDDSURFACEDESC2 pDesc){
		if ( ! (pDesc->ddpfPixelFormat.dwFlags & DDPF_RGB) ) {
			return; // Can't handle non-RGB surfaces
		}
		// We have to flip the Y axis to convert from D3D to openGL
		long destEndOfLineSkip = -2 * (width * 3);
		unsigned char* pDest = ((unsigned char*) pixels) + (height - 1) * width * 3 ;
		switch ( pDesc->ddpfPixelFormat.dwRGBBitCount ) {
		default:
			return;
		case 16:
			{
				unsigned short* pSource = (unsigned short*)
					(((unsigned char*) pDesc->lpSurface) + sx * sizeof(unsigned short) + sy * pDesc->lPitch);
				DWORD endOfLineSkip = pDesc->lPitch / sizeof(unsigned short) - pDesc->dwWidth;
				DWORD rMask = pDesc->ddpfPixelFormat.dwRBitMask;
				DWORD gMask = pDesc->ddpfPixelFormat.dwGBitMask;
				DWORD bMask = pDesc->ddpfPixelFormat.dwBBitMask;
				DWORD rShift = GetShift(rMask);
				DWORD rBits = GetNumberOfBits(rMask);
				DWORD gShift = GetShift(gMask);
				DWORD gBits = GetNumberOfBits(gMask);
				DWORD bShift = GetShift(bMask);
				DWORD bBits = GetNumberOfBits(bMask);
				for(DWORD y = 0; y < height; y++ ) {
					for (DWORD x = 0; x < width; x++ ) {
						unsigned short rgba = *pSource++;
						*pDest++ = ExtractAndNormalize(rgba, rShift, rBits, rMask);
						*pDest++ = ExtractAndNormalize(rgba, gShift, gBits, gMask);
						*pDest++ = ExtractAndNormalize(rgba, bShift, bBits, bMask);
					}
					pSource += endOfLineSkip;
					pDest += destEndOfLineSkip;
				}
			}
			break;
		case 32:
			{
				unsigned long* pSource = (unsigned long*)
					(((unsigned char*) pDesc->lpSurface) + sx * sizeof(unsigned long) + sy * pDesc->lPitch);
				DWORD endOfLineSkip = pDesc->lPitch / sizeof(unsigned long) - pDesc->dwWidth;
				for(DWORD y = 0; y < height; y++ ) {
					for (DWORD x = 0; x < width; x++ ) {
						unsigned long rgba = *pSource++;
						*pDest++ = RGBA_GETRED(rgba);
						*pDest++ = RGBA_GETGREEN(rgba);
						*pDest++ = RGBA_GETBLUE(rgba);
					}
					pSource += endOfLineSkip;
					pDest += destEndOfLineSkip;
				}
			}
			break;
		}
	}

#endif // Temporarily disable

	inline void glRotatef (GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
	{
		SetRenderStateDirty();
		D3DXMATRIX m;
		D3DXVECTOR3 v;
		v.x = x;
		v.y = y;
		v.z = z;
		// GL uses counterclockwise degrees, DX uses clockwise radians
		float dxAngle = angle * 3.14159265359 / 180;
		m_currentMatrixStack->RotateAxisLocal(&v, dxAngle);
		*m_currentMatrixStateDirty = true;
	}

	inline void glScalef (GLfloat x, GLfloat y, GLfloat z)
	{
		SetRenderStateDirty();
		D3DXMATRIX m;
		D3DXMatrixScaling(&m, x, y, z);
		m_currentMatrixStack->MultMatrixLocal(&m);
		*m_currentMatrixStateDirty = true;
	}

	void glShadeModel (GLenum mode)
	{
		if ( m_glShadeModel != mode )
		{
			SetRenderStateDirty();
			m_glShadeModel = mode;
			m_glShadeModelStateDirty = true;
		}
	}

	inline void glTexCoord2f (GLfloat s, GLfloat t)
	{
		m_OGLPrimitiveVertexBuffer.SetTextureCoord0(s, t);
	}

	inline void glTexCoord2fv (const GLfloat *v)
	{
		m_OGLPrimitiveVertexBuffer.SetTextureCoord0(v[0], v[1]);
	}

	void glTexEnvf (GLenum /* target */, GLenum /* pname */, GLfloat param)
	{
		// Ignore target, which must be GL_TEXTURE_ENV
		// Ignore pname, which must be GL_TEXTURE_ENV_MODE
		if ( m_textureState.GetTextEnvMode() != param ) 
		{
			SetRenderStateDirty();
			m_textureState.SetTextEnvMode(param);
		}
	}

	static int MipMapSize(DWORD width, DWORD height)
	{
		DWORD n = width < height? width : height;
		DWORD result = 1;
		while (n > (DWORD) (1 << result) ) 
		{
			result++;
		}
		return result;
	}

#define LOAD_OURSELVES

	void glTexImage2D (GLenum target, GLint level, GLint internalformat, GLsizei width,
		GLsizei height, GLint /* border */, GLenum format, GLenum type, const GLvoid *pixels)
	{
		HRESULT hr;
		if ( target != GL_TEXTURE_2D || type != GL_UNSIGNED_BYTE) 
		{
			InterpretError(E_FAIL);
			return;
		}

		bool isDynamic = format == GL_LUMINANCE; // Lightmaps use this format.

		DWORD dxWidth = width;
		DWORD dxHeight = height;

		D3DFORMAT srcPixelFormat = GLToDXPixelFormat(internalformat, format);
		D3DFORMAT destPixelFormat = srcPixelFormat;
		// Can the surface handle that format?
		hr = m_pD3D->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_d3dsdBackBuffer.Format,
			0, D3DRTYPE_TEXTURE, destPixelFormat);
		if ( FAILED(hr) ) 
		{
			if ( g_force16bitTextures ) 
			{
				destPixelFormat = D3DFMT_A4R4G4B4;
				hr = m_pD3D->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_d3dsdBackBuffer.Format,
					0, D3DRTYPE_TEXTURE, destPixelFormat);
				if ( FAILED(hr) ) 
				{
					// Don't know what to do.
					InterpretError(E_FAIL);
					return;
				}
			}
			else 
			{
				destPixelFormat = D3DFMT_A8R8G8B8;
				hr = m_pD3D->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_d3dsdBackBuffer.Format,
					0, D3DRTYPE_TEXTURE, destPixelFormat);
				if ( FAILED(hr) ) 
				{
					// The card can't handle this pixel format. Switch to D3DX_SF_A4R4G4B4
					destPixelFormat = D3DFMT_A4R4G4B4;
					hr = m_pD3D->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_d3dsdBackBuffer.Format,
						0, D3DRTYPE_TEXTURE, destPixelFormat);
					if ( FAILED(hr) )
					{
						// Don't know what to do.
						InterpretError(E_FAIL);
						return;
					}
				}
			}
		}

#ifdef LOAD_OURSELVES

		// Is the ENGINE handing us real texels? The converted buffer that reaches
		// the uploader is ~13 non-zero bytes and identical for every texture, so
		// either the source is empty or the conversion drops it. This says which.
		{
			static int sSrcLog = 0;
			if ( sSrcLog < 6 && pixels )
			{
				const unsigned char* s = (const unsigned char*)pixels;
				int nz = 0;
				const int n = width * height * 4;	// GL side is RGBA8 here

				for ( int k = 0; k < n; k++ )
				{
					if ( s[k] )
						nz++;
				}

				sSrcLog++;
				Sys_BootLog("src%d: %dx%d ifmt=%d fmt=0x%X nonzero=%d/%d [%02X %02X %02X %02X]\n",
							sSrcLog, width, height, internalformat, format, nz, n,
							s[0], s[1], s[2], s[3]);
			}
		}

		char* goodSizeBits = (char*) pixels;
		if ( dxWidth != (DWORD) width || dxHeight != (DWORD) height )
		{
			// Most likely this is because there is a 256 x 256 limit on the texture size.
			goodSizeBits = new char[sizeof(DWORD) * dxWidth * dxHeight]; 
			DWORD* dest = ((DWORD*) goodSizeBits);
			for ( DWORD y = 0; y < dxHeight; y++) 
			{
				DWORD sy = y * height / dxHeight;
				for(DWORD x = 0; x < dxWidth; x++) 
				{
					DWORD sx = x * width / dxWidth;
					DWORD* source = ((DWORD*) pixels) + sy * dxWidth + sx;
					*dest++ = *source;
				}
			}
			width = dxWidth;
			height = dxHeight;
		}
		// TODO: Convert the pixels on the fly while copying into the DX texture.
		char* compatablePixels;
		DWORD compatablePixelsPitch;

		hr = ConvertToCompatablePixels(internalformat, width, height, format,
				type, destPixelFormat, goodSizeBits, &compatablePixels, &compatablePixelsPitch);

		if ( goodSizeBits != pixels ) 
		{
			delete [] goodSizeBits;
		}
		if ( FAILED(hr))
		{
			InterpretError(hr);
			return;
		}

#endif

		IDirect3DTexture8* pMipMap = m_textures.GetMipMap();
		if ( pMipMap )
		{
			// DX8 textures don't know much. Always reset texture for level zero.
			if ( level == 0 ) 
			{
				m_textures.SetTexture(NULL, D3DFMT_UNKNOWN, 0);
				pMipMap = 0;
			}
			// For non-square textures, OpenGL uses more MIPMAP levels than DirectX does.
			else if ( level >= (int)pMipMap->GetLevelCount() ) 
			{
				return;
			}
		}

		if( ! pMipMap) 
		{
			int levels = 1;
			if ( m_hintGenerateMipMaps )
				levels = MipMapSize(width, height);

			hr = m_pD3DDev->CreateTexture(width, height, levels, 0, destPixelFormat, D3DPOOL_MANAGED, &pMipMap);

			if ( FAILED(hr) )
			{
				// Say so loudly. Now that uploads actually populate textures the
				// 64 MB budget is real, and a silent allocation failure here
				// leaves a null texture entry for the render state to trip over
				// later - far from the actual cause.
				MEMORYSTATUS ms;
				GlobalMemoryStatus(&ms);
				Sys_BootLog("CreateTexture FAILED %dx%d levels=%d fmt=0x%08X hr=0x%08X (%lu KB free)\n",
							width, height, levels, (unsigned)destPixelFormat, (unsigned)hr,
							(unsigned long)(ms.dwAvailPhys / 1024));

				InterpretError(hr);
				return;
			}
			m_textures.SetTexture(pMipMap, destPixelFormat, internalformat);
		}

		glTexSubImage2D_Imp(pMipMap, level, 0, 0, width, height, format, type, compatablePixels, compatablePixelsPitch);

  		if ( FAILED(hr) ) 
		{
			InterpretError(hr);
			return;
		}
	}

	void glTexParameterf (GLenum target, GLenum pname, GLfloat param)
	{
		switch(target)
		{
		case GL_TEXTURE_2D:
			{
				SetRenderStateDirty();
				TextureEntry* current = m_textures.GetCurrentEntry();
				m_textureState.DirtyTexture(m_textures.GetCurrentID());
				
				switch(pname)
				{
				case GL_TEXTURE_MIN_FILTER:
					current->m_glTexParameter2DMinFilter = param;
					break;
				case GL_TEXTURE_MAG_FILTER:
					current->m_glTexParameter2DMagFilter = param;
					break;
				case GL_TEXTURE_WRAP_S:
					current->m_glTexParameter2DWrapS = param;
					break;
				case GL_TEXTURE_WRAP_T:
					current->m_glTexParameter2DWrapT = param;
					break;
				case D3D_TEXTURE_MAXANISOTROPY:
					current->m_maxAnisotropy = param;
					break;
				default:
					LocalDebugBreak();
				}
			}
			break;
		default:
			LocalDebugBreak();
			break;
		}
	}

	void glTexSubImage2D (GLenum target, GLint level,
		GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
		GLenum format, GLenum type, const GLvoid *pixels)
	{
		if ( target != GL_TEXTURE_2D ) 
		{
			LocalDebugBreak();
			return;
		}

		if ( width <= 0 || height <= 0 )
			return;

		IDirect3DTexture8* pTexture = m_textures.GetMipMap();
		if ( ! pTexture ) 
			return;

		internalEnd(); // We may have a pending drawing using the old texture state.

		// To do: Convert the pixels on the fly while copying into the DX texture.

		char* compatablePixels = 0;
		DWORD compatablePixelsPitch;
		if ( FAILED(ConvertToCompatablePixels(m_textures.GetInternalFormat(),
				width, height,
				format, type, m_textures.GetSurfaceFormat(),
				pixels, &compatablePixels, &compatablePixelsPitch))) 
		{
			LocalDebugBreak();
			return;
		}

		glTexSubImage2D_Imp(pTexture, level, xoffset, yoffset, width, height, format, type, compatablePixels, compatablePixelsPitch);
	}

	char* StickyAlloc(DWORD size)
	{
		if ( m_stickyAllocSize < size ) 
		{
			delete [] m_stickyAlloc;
			m_stickyAlloc = new char[size];
			m_stickyAllocSize = size;
		}
		return m_stickyAlloc;
	}

// Slower than just locking and unlocking. But both are really slow on NVIDIA hardware, due
// to texture swizzleing / unswizzleing.
// #define USE_IMAGE_SURFACE

	// Bytes per texel for every format GLToDXPixelFormat can produce, linear
	// variants included. The old code worked this out AFTER the upload, which
	// meant the copy above it had already run with no idea of the texel size.
	static int D3DFormatBytesPerPixel (D3DFORMAT fmt)
	{
		switch ( fmt )
		{
		case D3DFMT_P8:
		case D3DFMT_AL8:
		case D3DFMT_A8:
		case D3DFMT_L8:
			return 1;

		case D3DFMT_R5G6B5:
		case D3DFMT_A1R5G5B5:
		case D3DFMT_A4R4G4B4:
		case D3DFMT_A8L8:
			return 2;

		case D3DFMT_A8R8G8B8:
		case D3DFMT_X8R8G8B8:
			return 4;

		default:
			return 4;
		}
	}

	// Linear formats are stored row-major and must NOT be swizzled.
	static bool D3DFormatIsLinear (D3DFORMAT fmt)
	{
		switch ( fmt )
		{
		case D3DFMT_LIN_A8R8G8B8:
		case D3DFMT_LIN_X8R8G8B8:
		case D3DFMT_LIN_R5G6B5:
		case D3DFMT_LIN_A4R4G4B4:
		case D3DFMT_LIN_A8:
		case D3DFMT_LIN_L8:
			return true;
		default:
			return false;
		}
	}

	// Upload linear pixels into a swizzled (Morton order) texture.
	//
	// XGSwizzleRect converts a linear source buffer straight into one, which is
	// what the API is for. The previous version instead memcpy'd linear rows
	// into the swizzled texture, handed that same mip level to
	// D3DXLoadSurfaceFromSurface as a source while still locked, and swizzled
	// the result back over itself - so no texture ever held correct texels, and
	// the world came out black while untextured UI quads drew fine.
	void glTexSubImage2D_Imp (IDirect3DTexture8* pMipMap, GLint level,
		GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
		GLenum /* format */, GLenum /* type */, const char* compatablePixels, int compatablePixelsPitch)
	{
		D3DSURFACE_DESC desc;

		if ( !pMipMap || !compatablePixels || width <= 0 || height <= 0 )
			return;

		if ( FAILED(pMipMap->GetLevelDesc(level, &desc)) )
			return;

		const int bytes = D3DFormatBytesPerPixel(desc.Format);

		// First few uploads only: does real texel data actually arrive here, and
		// is the destination the size/format we think? Cheaper than another round
		// of reasoning about a path with three plausible failure points.
		static int sUploadLog = 0;
		if ( sUploadLog < 8 )
		{
			const unsigned char* s = (const unsigned char*)compatablePixels;
			sUploadLog++;
			Sys_BootLog("tex%d: %dx%d lvl=%d off=%d,%d dst=%ux%u fmt=0x%08X bpp=%d "
						"srcpitch=%d px=[%02X %02X %02X %02X][%02X %02X %02X %02X]\n",
						sUploadLog, width, height, level, xoffset, yoffset,
						desc.Width, desc.Height, (unsigned)desc.Format, bytes,
						compatablePixelsPitch,
						s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]);
		}

		D3DLOCKED_RECT lockedRect;
		HRESULT hr = pMipMap->LockRect(level, &lockedRect, NULL, 0);

		if ( FAILED(hr) )
		{
			InterpretError(hr);
			return;
		}

		if ( D3DFormatIsLinear(desc.Format) )
		{
			// Row copy, honouring the destination pitch and the sub-rect origin.
			const char* sp = compatablePixels;
			char*       dp = (char*)lockedRect.pBits
							 + yoffset * lockedRect.Pitch
							 + xoffset * bytes;

			for ( GLsizei i = 0; i < height; i++ )
			{
				memcpy(dp, sp, width * bytes);
				sp += compatablePixelsPitch;
				dp += lockedRect.Pitch;
			}
		}
		else if ( xoffset == 0 && yoffset == 0 &&
				  width == (GLsizei)desc.Width && height == (GLsizei)desc.Height )
		{
			// Whole-texture upload: the documented fast path.
			XGSwizzleRect(compatablePixels, compatablePixelsPitch, NULL,
						  lockedRect.pBits, desc.Width, desc.Height, NULL, bytes);
		}
		else
		{
			// Partial update - lightmaps take this path every frame.
			RECT  srcRect;
			POINT dstPoint;

			srcRect.left   = 0;
			srcRect.top    = 0;
			srcRect.right  = width;
			srcRect.bottom = height;

			dstPoint.x = xoffset;
			dstPoint.y = yoffset;

			XGSwizzleRect(compatablePixels, compatablePixelsPitch, &srcRect,
						  lockedRect.pBits, desc.Width, desc.Height, &dstPoint, bytes);
		}

		pMipMap->UnlockRect(level);
	}

	inline void glTranslatef (GLfloat x, GLfloat y, GLfloat z)
	{
		SetRenderStateDirty();
		D3DXMATRIX m;
		D3DXMatrixTranslation(&m, x, y, z);
		m_currentMatrixStack->MultMatrixLocal(&m);
		*m_currentMatrixStateDirty = true;
	}

	inline void glVertex2f (GLfloat x, GLfloat y)
	{
		m_OGLPrimitiveVertexBuffer.SetVertex(x, y, 0);
	}

	inline void glVertex3f (GLfloat x, GLfloat y, GLfloat z)
	{
		m_OGLPrimitiveVertexBuffer.SetVertex(x, y, z);
	}

	inline void glVertex3fv (const GLfloat *v)
	{
		m_OGLPrimitiveVertexBuffer.SetVertex(v[0], v[1], v[2]);
	}

	// the vertex buffer is strictly 3-component, so the homogeneous
	// form has to be divided through. Vril only uses this for sky verts, where
	// w is always 1, but doing the divide keeps it honest.
	inline void glVertex4fv (const GLfloat *v)
	{
		if ( v[3] != 0.0f && v[3] != 1.0f )
		{
			float inv = 1.0f / v[3];
			m_OGLPrimitiveVertexBuffer.SetVertex(v[0] * inv, v[1] * inv, v[2] * inv);
		}
		else
		{
			m_OGLPrimitiveVertexBuffer.SetVertex(v[0], v[1], v[2]);
		}
	}

	void glViewport (GLint x, GLint y, GLsizei width, GLsizei height)
	{
		if ( m_glViewPortX != x || m_glViewPortY != y ||
			m_glViewPortWidth != width || m_glViewPortHeight != height ) 
		{
			SetRenderStateDirty();
			m_glViewPortX = x;
			m_glViewPortY = y;
			m_glViewPortWidth = width;
			m_glViewPortHeight = height;

			m_bViewPortDirty = true;
		}
	}

	D3DDevice* GetD3DDevice() { return m_pD3DDev; }

	void SwapBuffers()
	{
		internalEnd();

		// EndScene was called unconditionally, including on a frame where
		// nothing ever opened one. Begin/End have to balance, so make sure a
		// scene exists before closing it rather than closing one that is not
		// there.
		internalBeginScene();

		m_pD3DDev->EndScene();
		m_needBeginScene = true;

		// capture here rather than from GL_EndRendering. internalEnd() closes
		// the primitive batch without calling EndScene, so a readback before
		// this point samples uncommitted commands - a mostly-black frame with a
		// few surviving bands, which looked enough like broken rendering to send
		// the investigation the wrong way twice. after EndScene and before
		// Present is the only window where the frame is complete and still the
		// current render target
		{
			static int sFrameLog = 0;
			if ( sFrameLog < 6 )
			{
				sFrameLog++;
				Sys_BootLog("frame%d: draws=%u prims=%u failed=%u\n",
							sFrameLog, g_drawCalls, g_drawPrims, g_drawFails);
			}
			g_lastDrawCalls = g_drawCalls;
			g_lastDrawPrims = g_drawPrims;
			g_lastDrawFails = g_drawFails;
			g_drawCalls = g_drawPrims = g_drawFails = 0;
		}

		if ( gpFakeGLCaptureHook )
			gpFakeGLCaptureHook();
#if 0
		static int frameCounter;
		frameCounter++;
		char buf[100];
		sprintf(buf, "Present %d\n", frameCounter);
		OutputDebugString(buf);
#endif


#if 0 //PROFILE
#define MB	(1024*1024)
#define AddStr(a,b) (pstrOut += wsprintf( pstrOut, a, b ))

		MEMORYSTATUS stat;
		CHAR strOut[1024], *pstrOut;

		// Get the memory status.
		GlobalMemoryStatus( &stat );

		// Setup the output string.
		pstrOut = strOut;
		AddStr( "%4d total MB of virtual memory.\n", stat.dwTotalVirtual / MB );
		AddStr( "%4d  free MB of virtual memory.\n", stat.dwAvailVirtual / MB );
		AddStr( "%4d total MB of physical memory.\n", stat.dwTotalPhys / MB );
		AddStr( "%4d  free MB of physical memory.\n", stat.dwAvailPhys / MB );
		AddStr( "%4d total MB of paging file.\n", stat.dwTotalPageFile / MB );
		AddStr( "%4d  free MB of paging file.\n", stat.dwAvailPageFile / MB );
		AddStr( "%4d  percent of memory is in use.\n", stat.dwMemoryLoad );

		// Output the string.
		OutputDebugString( strOut );
#endif

#ifdef PROFILE
D3DPERF_SetShowFrameRateInterval( 1000 );
#endif

        m_pD3DDev->Present(NULL, NULL, NULL, NULL);
#if 0
		if ( frameCounter == 3 )
		{
			Sleep(1700);
			LocalDebugBreak();
		}
#endif
	}

	void SetGammaRamp(const unsigned char* gammaTable)
	{
		if ( ! m_pD3DDev )
			return;

		D3DGAMMARAMP gammaRamp;
		for(int i = 0; i < 256; i++ )
		{
			WORD value = gammaTable[i];
			value = value + (value << 8); // * 257
			gammaRamp.red[i] = value;
			gammaRamp.green[i] = value;
			gammaRamp.blue[i] = value;
		}
		m_pD3DDev->SetGammaRamp(D3DSGR_NO_CALIBRATION, &gammaRamp);
	}

	// The gamma ramp isn't a property of our device - SetGammaRamp programs the
	// console's video encoder, and exiting a title doesn't put it back. Both
	// ways out of here are warm reboots, so whatever we leave behind is what the
	// dashboard comes up with, and it survives every soft reset after that.
	// Reads as the console having been altered rather than a program misbehaving.
	void RestoreGammaRamp()
	{
		if ( ! m_pD3DDev )
			return;

		D3DGAMMARAMP gammaRamp;
		for(int i = 0; i < 256; i++ )
		{
			WORD value = (WORD)(i + (i << 8));	// i * 257: linear, 0..65535
			gammaRamp.red[i] = value;
			gammaRamp.green[i] = value;
			gammaRamp.blue[i] = value;
		}
		m_pD3DDev->SetGammaRamp(D3DSGR_NO_CALIBRATION, &gammaRamp);
	}

	void Hint_GenerateMipMaps(int value)
	{
		m_hintGenerateMipMaps = value != 0;
	}

	void EvictTextures()
	{
		// MARTY - Not available on the XBox!
		//m_pD3DDev->ResourceManagerDiscardBytes(0);
	}
private:

	void SetRenderStateDirty()
	{
		if ( ! m_glRenderStateDirty )
		{
			internalEnd();
			m_glRenderStateDirty = true;
		}
	}

	HRESULT HandleWindowedModeChanges()
	{
		return S_OK;
	}

	void SetGLRenderState()
	{
		if ( ! m_glRenderStateDirty )
		{
			return;
		}
		m_glRenderStateDirty = false;
		HRESULT hr;
		if ( m_glAlphaStateDirty )
		{
			m_glAlphaStateDirty = false;

			// diagnostic lever, toggled at runtime by d3dSetDisableAlphaTest.
			// with GL_ALPHA_TEST on from startup, wrong sampled alpha discards
			// every textured pixel while untextured geometry draws normally -
			// which is exactly what "coloured UI quads, no text, no world"
			// looks like. turning it off separates that from a sampling failure
			const BOOL alphaOn = (m_glAlphaTest && !g_disableAlphaTest) ? TRUE : FALSE;

			m_pD3DDev->SetRenderState( D3DRS_ALPHATESTENABLE, alphaOn );
			m_pD3DDev->SetRenderState(D3DRS_ALPHAFUNC,
				alphaOn ? GLToDXCompare(m_glAlphaFunc) : D3DCMP_ALWAYS);
			m_pD3DDev->SetRenderState(D3DRS_ALPHAREF, 255 * m_glAlphaFuncRef);
		}
		if ( m_glBlendStateDirty )
		{
			m_glBlendStateDirty = false;
			// Alpha blending
			DWORD srcBlend = m_glBlend ? GLToDXSBlend(m_glBlendFuncSFactor) : D3DBLEND_ONE;
			DWORD destBlend = m_glBlend ? GLToDXDBlend(m_glBlendFuncDFactor) : D3DBLEND_ZERO;
			m_pD3DDev->SetRenderState( D3DRS_SRCBLEND,  srcBlend );
			m_pD3DDev->SetRenderState( D3DRS_DESTBLEND, destBlend );
			m_pD3DDev->SetRenderState( D3DRS_ALPHABLENDENABLE, m_glBlend ? TRUE : FALSE );
		}
		if ( m_glCullStateDirty )
		{
			m_glCullStateDirty = false;
			D3DCULL cull = D3DCULL_NONE;
			if ( m_glCullFace )
			{
				// GL_FRONT fell into default: and was treated as GL_BACK, and
				// GL_Init calls glCullFace(GL_FRONT) - so every cull decision
				// took the wrong branch. the original carried a "should deal
				// with frontface function" note.
				//
				// whether D3D agrees depends on the handedness of the
				// projection, which is what r_cullmode is for: it overrides the
				// choice live rather than being reasoned about
				switch(m_glCullFaceMode)
				{
				case GL_FRONT:
					cull = D3DCULL_CCW;
					break;
				case GL_FRONT_AND_BACK:
					// Nothing survives; D3D has no direct equivalent.
					cull = D3DCULL_NONE;
					break;
				default:
				case GL_BACK:
					cull = D3DCULL_CW;
					break;
				}
			}

			// r_cullmode override: 1=NONE, 2=CW, 3=CCW, anything else = the
			// translation above.
			switch ( g_cullModeOverride )
			{
			case 1: cull = D3DCULL_NONE; break;
			case 2: cull = D3DCULL_CW;   break;
			case 3: cull = D3DCULL_CCW;  break;
			default: break;
			}
			hr = m_pD3DDev->SetRenderState(D3DRS_CULLMODE, cull);
			if ( FAILED(hr) ){
				InterpretError(hr);
			}
		}
		if ( m_glShadeModelStateDirty )
		{
			m_glShadeModelStateDirty = false;
			// Shade model
			m_pD3DDev->SetRenderState( D3DRS_SHADEMODE, 
				m_glShadeModel == GL_SMOOTH ? D3DSHADE_GOURAUD : D3DSHADE_FLAT );
		}
			
		{
			m_textureState.SetTextureStageState(m_pD3DDev, &m_textures);
		}

		if ( m_glDepthStateDirty ) 
		{
			m_glDepthStateDirty = false;
			m_pD3DDev->SetRenderState( D3DRS_ZENABLE, m_glDepthTest ? D3DZB_TRUE : D3DZB_FALSE);
			m_pD3DDev->SetRenderState( D3DRS_ZWRITEENABLE, m_glDepthMask ? TRUE : FALSE);
			DWORD zfunc = GLToDXCompare(m_glDepthFunc);
			m_pD3DDev->SetRenderState( D3DRS_ZFUNC, zfunc );
		}
		if ( m_modelViewMatrixStateDirty ) 
		{
			m_modelViewMatrixStateDirty = false;
			m_pD3DDev->SetTransform( D3DTS_WORLD, m_modelViewMatrixStack->GetTop() );
		}
		if ( m_viewMatrixStateDirty ) 
		{
			m_viewMatrixStateDirty = false;
			m_pD3DDev->SetTransform( D3DTS_VIEW, & m_d3dViewMatrix );
		}
		if ( m_projectionMatrixStateDirty ) 
		{
			m_projectionMatrixStateDirty = false;
			m_pD3DDev->SetTransform( D3DTS_PROJECTION, m_projectionMatrixStack->GetTop() );
		}
		if ( m_textureMatrixStateDirty )
		{
			m_textureMatrixStateDirty = false;
			m_pD3DDev->SetTransform( D3DTS_TEXTURE0, m_textureMatrixStack->GetTop() );
		}
		if ( m_bViewPortDirty )
		{
			m_bViewPortDirty = false;
			D3DVIEWPORT8 viewData;

			// the origin was pinned to 0,0 with the real values commented out,
			// so any viewport smaller than the screen anchored to the top left.
			// nothing noticed while they were all full-screen; the safe zone
			// shrinks one, and the UI slid into the corner. Y flips because GL
			// measures the origin from the bottom and D3D from the top.
			//
			// the clamp isn't optional. R_SetupGL over-expands the view rect by
			// a pixel each side, so the origin can come in negative - and
			// D3DVIEWPORT8 takes DWORDs, so that becomes an enormous positive
			// one and locks the GPU rather than failing. GL just clips it.
			{
				const int surfW = (int)m_d3dsdBackBuffer.Width;
				const int surfH = (int)m_d3dsdBackBuffer.Height;

				int vx = m_glViewPortX;
				int vy = surfH - (m_glViewPortY + m_glViewPortHeight);
				int vw = m_glViewPortWidth;
				int vh = m_glViewPortHeight;

				if ( vx < 0 ) { vw += vx; vx = 0; }
				if ( vy < 0 ) { vh += vy; vy = 0; }

				if ( vx > surfW ) vx = surfW;
				if ( vy > surfH ) vy = surfH;

				if ( vx + vw > surfW ) vw = surfW - vx;
				if ( vy + vh > surfH ) vh = surfH - vy;

				if ( vw < 1 ) vw = 1;
				if ( vh < 1 ) vh = 1;

				viewData.X = (DWORD)vx;
				viewData.Y = (DWORD)vy;
				viewData.Width  = (DWORD)vw;
				viewData.Height = (DWORD)vh;
			}
			viewData.MinZ = m_glDepthRangeNear;     
			viewData.MaxZ = m_glDepthRangeFar;
			m_pD3DDev->SetViewport(&viewData);
		}
	}

	void EnsureDriverInfo() 
	{
		if ( ! m_vendor ) 
		{
			m_pD3D->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &m_dddi);
			m_vendor = m_dddi.Driver;
			m_renderer = m_dddi.Description;
			wsprintf(m_version, "%u.%u.%u.%u %u.%u.%u.%u %u", 
				HIWORD(m_dddi.DriverVersion.HighPart),
				LOWORD(m_dddi.DriverVersion.HighPart),
				HIWORD(m_dddi.DriverVersion.LowPart),
				LOWORD(m_dddi.DriverVersion.LowPart),
				m_dddi.VendorId,
				m_dddi.DeviceId,
				m_dddi.SubSysId,
				m_dddi.Revision,
				m_dddi.WHQLLevel
				);
			if ( m_textureState.GetMaxStages() > 1 ) 
			{
				m_extensions = " GL_SGIS_multitexture GL_EXT_texture_object ";
			}
			else 
			{
				m_extensions = " GL_EXT_texture_object ";
			}
		}
	}

	D3DFORMAT GLToDXPixelFormat(GLint internalformat, GLenum format)
	{
		internalformat = NormalizeInternalFormat(internalformat);

		D3DFORMAT d3dFormat = D3DFMT_UNKNOWN;
		if ( g_force16bitTextures ) 
		{
			switch ( format ) 
			{
			case GL_RGBA:
				switch ( internalformat ) 
				{
				default:
				case 4:
//					d3dFormat = D3DFMT_A1R5G5B5; break;
					d3dFormat = D3DFMT_A4R4G4B4; break;
				case 3:
					d3dFormat = D3DFMT_R5G6B5; break;
				}
				break;
			case GL_COLOR_INDEX: d3dFormat = D3DFMT_P8; break;
			case GL_LUMINANCE: d3dFormat = D3DFMT_L8; break;
			case GL_ALPHA: d3dFormat = D3DFMT_A8; break;
			case GL_INTENSITY: d3dFormat = D3DFMT_L8; break;
			case GL_RGBA4: d3dFormat = D3DFMT_A4R4G4B4; break;
			default:
				InterpretError(E_FAIL);
			}
		}
		else 
		{
			// for
			switch ( format ) 
			{
			case GL_RGBA:
				switch ( internalformat ) 
				{
				default:
				case 4:
					d3dFormat = D3DFMT_A8R8G8B8; break;
				case 3:
					d3dFormat = D3DFMT_X8R8G8B8; break;
				}
				break;
			case GL_COLOR_INDEX: d3dFormat = D3DFMT_P8; break;
			case GL_LUMINANCE: d3dFormat = D3DFMT_L8; break;
			case GL_ALPHA: d3dFormat = D3DFMT_A8; break;
			case GL_INTENSITY: d3dFormat = D3DFMT_L8; break;
			case GL_RGBA4: d3dFormat = D3DFMT_A4R4G4B4; break;
			default:
				InterpretError(E_FAIL);
			}
		}
		return d3dFormat;
	}

// Avoid warning 4061, enumerant 'foo' in switch of enum 'bar' is not explicitly handled by a case label.
#pragma warning( push )
#pragma warning( disable : 4061)

	// an internal format arrives as either a component count (the GL 1.0 form)
	// or a symbolic constant. every conversion switch below was written for the
	// count form only, so GL_RGBA fell through to default:, hit a
	// LocalDebugBreak that is silent on retail hardware, and returned the
	// scratch buffer untouched - every texture uploaded from stale mostly-zero
	// memory, which is why textured geometry sampled black
	static GLint NormalizeInternalFormat (GLint internalformat)
	{
		switch ( internalformat )
		{
		case GL_ALPHA: case GL_LUMINANCE: case GL_INTENSITY:
		case GL_ALPHA8: case GL_LUMINANCE8:
			return 1;

		case GL_LUMINANCE_ALPHA:
			return 2;

		case GL_RGB: case GL_RGB8: case GL_R3_G3_B2: case GL_RGB5:
			return 3;

		case GL_RGBA: case GL_RGBA8: case GL_RGBA4: case GL_RGB5_A1:
			return 4;

		default:
			// Already a component count (or something we cannot interpret, in
			// which case the switches below still reject it loudly).
			return internalformat;
		}
	}

		HRESULT ConvertToCompatablePixels(GLint internalformat,
		GLsizei width, GLsizei height,
		GLenum /* format */, GLenum type,
		D3DFORMAT dxPixelFormat,
		const GLvoid *pixels, char**  compatablePixels,
		DWORD* newPitch){
		HRESULT hr = S_OK;
		if ( type != GL_UNSIGNED_BYTE )
		{
			return E_FAIL;
		}

		internalformat = NormalizeInternalFormat(internalformat);
		switch ( dxPixelFormat )
		{
		default:
			LocalDebugBreak();
			break;
		case D3DFMT_P8:
		case D3DFMT_L8:
		case D3DFMT_A8:
			{
				char* copy = StickyAlloc(width*height);
				memcpy(copy,pixels,width * height);
				*compatablePixels = copy;
				if ( newPitch )
					*newPitch = width;
			}
			break;
		case D3DFMT_A4R4G4B4:
			{
				int textureElementSize = 2;
				const unsigned char* glpixels = (const unsigned char*) pixels;
				char* dxpixels = StickyAlloc(textureElementSize * width * height);
				switch ( internalformat )
				{
				default:
					LocalDebugBreak();
					break;
				case 1:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const unsigned char* sp = glpixels + (y*width+x);
								unsigned short v;
								unsigned short s = 0xf & (sp[0] >> 4);
								v = s; // blue
								v |= s << 4; // green
								v |= s << 8; // red
								v |= s << 12; // alpha
								*dp = v;
							}
						}
					}
					break;
				case 3:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const unsigned char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0xf & (sp[2] >> 4)); // blue
								v |= (0xf & (sp[1] >> 4)) << 4; // green
								v |= (0xf & (sp[0] >> 4)) << 8; // red
								v |= 0xf000; // alpha
								*dp = v;
							}
						}
					}
					break;
				case 4:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*)(dxpixels + (y*width+x)*textureElementSize);
								const unsigned char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0xf & (sp[2] >> 4)); // blue
								v |= (0xf & (sp[1] >> 4)) << 4; // green
								v |= (0xf & (sp[0] >> 4)) << 8; // red
								v |= (0xf & (sp[3] >> 4)) << 12; // alpha
								*dp = v;
							}
						}
					}
					break;
				}
				*compatablePixels = dxpixels;
				if ( newPitch )
					*newPitch = 2 * width;
			}
			break;
		case D3DFMT_R5G6B5:
			{
				int textureElementSize = 2;
				const char* glpixels = (const char*) pixels;
				char* dxpixels = StickyAlloc(textureElementSize * width * height);
				switch ( internalformat ) 
				{
				default:
					LocalDebugBreak();
					break;
				case 1:
					{
						for(int y = 0; y < height; y++){
							for(int x = 0; x < width; x++){
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x);
								unsigned short v;
								v = (0x1f & (sp[0] >> 3)); // blue
								v |= (0x3f & (sp[0] >> 2)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 11; // red
								*dp = v;
							}
						}
					}
					break;
				case 3:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0x1f & (sp[2] >> 3)); // blue
								v |= (0x3f & (sp[1] >> 2)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 11; // red
								*dp = v;
							}
						}
					}
					break;
				case 4:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0x1f & (sp[2] >> 3)); // blue
								v |= (0x3f & (sp[1] >> 2)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 11; // red
								*dp = v;
							}
						}
					}
					break;
				}
				*compatablePixels = dxpixels;
				if ( newPitch )
					*newPitch = 2 * width;
			}
			break;
		case D3DFMT_X1R5G5B5:
			{
				int textureElementSize = 2;
				const char* glpixels = (const char*) pixels;
				char* dxpixels = StickyAlloc(textureElementSize * width * height);
				switch ( internalformat ) 
				{
				default:
					LocalDebugBreak();
					break;
				case 1:
					{
#define RGBTOR5G5B5(R, G, B) (0x8000 |  (0x1f & ((B) >> 3)) | ((0x1f & ((G) >> 3)) << 5) | ((0x1f & ((R) >> 3)) << 10))
#define Y5TOR5G5B5(Y) (0x8000 | ((Y) << 10) | ((Y) << 5) | (Y))
						static const unsigned short table[32] = {
							Y5TOR5G5B5(0), Y5TOR5G5B5(1), Y5TOR5G5B5(2), Y5TOR5G5B5(3),
							Y5TOR5G5B5(4), Y5TOR5G5B5(5), Y5TOR5G5B5(6), Y5TOR5G5B5(7),
							Y5TOR5G5B5(8), Y5TOR5G5B5(9), Y5TOR5G5B5(10), Y5TOR5G5B5(11),
							Y5TOR5G5B5(12), Y5TOR5G5B5(13), Y5TOR5G5B5(14), Y5TOR5G5B5(15),
							Y5TOR5G5B5(16), Y5TOR5G5B5(17), Y5TOR5G5B5(18), Y5TOR5G5B5(19),
							Y5TOR5G5B5(20), Y5TOR5G5B5(21), Y5TOR5G5B5(22), Y5TOR5G5B5(23),
							Y5TOR5G5B5(24), Y5TOR5G5B5(25), Y5TOR5G5B5(26), Y5TOR5G5B5(27),
							Y5TOR5G5B5(28), Y5TOR5G5B5(29), Y5TOR5G5B5(30), Y5TOR5G5B5(31)
						};
						unsigned short* dp = (unsigned short*) dxpixels;
						const unsigned char* sp = (const unsigned char*) glpixels;
						int numPixels = height * width;
						int i = numPixels >> 2;
						while(i > 0) {
							*dp++ = table[(*sp++) >> 3];
							*dp++ = table[(*sp++) >> 3];
							*dp++ = table[(*sp++) >> 3];
							*dp++ = table[(*sp++) >> 3];
							--i;
						}

						i = numPixels & 3;
						while(i > 0) {
							*dp++ = table[(*sp++) >> 3];
							--i;
						}
					}
					break;
				case 3:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const unsigned char* sp = (const unsigned char*) glpixels + (y*width+x)*4;
								unsigned short v;
								v = (sp[2] >> 3); // blue
								v |= (sp[1] >> 3) << 5; // green
								v |= (sp[0] >> 3) << 10; // red
								v |= 0x8000; // alpha
								*dp = v;
							}
						}
					}
					break;
				case 4:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const unsigned char* sp = (const unsigned char*) glpixels + (y*width+x)*4;
								unsigned short v;
								v = (sp[2] >> 3); // blue
								v |= (sp[1] >> 3) << 5; // green
								v |= (sp[0] >> 3) << 10; // red
								v |= 0x8000; // alpha
								*dp = v;
							}
						}
					}
					break;
				}
				*compatablePixels = dxpixels;
				if ( newPitch ) {
					*newPitch = 2 * width;
				}
			}
			break;
		case D3DFMT_A1R5G5B5:
			{
				int textureElementSize = 2;
				const char* glpixels = (const char*) pixels;
				char* dxpixels = StickyAlloc(textureElementSize * width * height);
				switch ( internalformat ) 
				{
				default:
					LocalDebugBreak();
					break;
				case 1:
					{
						for(int y = 0; y < height; y++){
							for(int x = 0; x < width; x++){
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x);
								unsigned short v;
								v = (0x1f & (sp[0] >> 3)); // blue
								v |= (0x1f & (sp[0] >> 3)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 10; // red
								v |= (0x01 & (sp[0] >> 7)) << 15; // alpha
								*dp = v;
							}
						}
					}
					break;
				case 3:
					{
						for(int y = 0; y < height; y++){
							for(int x = 0; x < width; x++){
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0x1f & (sp[2] >> 3)); // blue
								v |= (0x1f & (sp[1] >> 3)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 10; // red
								v |= 0x8000; // alpha
								*dp = v;
							}
						}
					}
					break;
				case 4:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								unsigned short* dp = (unsigned short*) (dxpixels + (y*width+x)*textureElementSize);
								const char* sp = glpixels + (y*width+x)*4;
								unsigned short v;
								v = (0x1f & (sp[2] >> 3)); // blue
								v |= (0x1f & (sp[1] >> 3)) << 5; // green
								v |= (0x1f & (sp[0] >> 3)) << 10; // red
								v |= (0x01 & (sp[3] >> 7)) << 15; // alpha
								*dp = v;
							}
						}
					}
					break;
				}
				*compatablePixels = dxpixels;
				if ( newPitch ) {
					*newPitch = 2 * width;
				}
			}
			break;
		case D3DFMT_X8R8G8B8:
		case D3DFMT_A8R8G8B8:
			{
				int textureElementSize = 4;
				const char* glpixels = (const char*) pixels;
				char* dxpixels = StickyAlloc(textureElementSize * width * height);
				switch ( internalformat )
				{
				default:
					LocalDebugBreak();
					break;
				case 1:
					{
						for(int y = 0; y < height; y++){
							for(int x = 0; x < width; x++){
								char* dp = dxpixels + (y*width+x)*textureElementSize;
								const char* sp = glpixels + (y*width+x);
								dp[0] = sp[0]; // blue
								dp[1] = sp[0]; // green
								dp[2] = sp[0]; // red
								dp[3] = sp[0];
							}
						}
					}
					break;
				case 3:
					{
						for(int y = 0; y < height; y++){
							for(int x = 0; x < width; x++){
								unsigned char* dp = (unsigned char*) dxpixels + (y*width+x)*textureElementSize;
								const unsigned char* sp = (unsigned char*) glpixels + (y*width+x)*4;
								dp[0] = sp[2]; // blue
								dp[1] = sp[1]; // green
								dp[2] = sp[0]; // red
								dp[3] = 0xff;
							}
						}
					}
					break;
				case 4:
					{
						for(int y = 0; y < height; y++)
						{
							for(int x = 0; x < width; x++)
							{
								char* dp = dxpixels + (y*width+x)*textureElementSize;
								const char* sp = glpixels + (y*width+x)*4;
								dp[0] = sp[2]; // blue
								dp[1] = sp[1]; // green
								dp[2] = sp[0]; // red
								dp[3] = sp[3]; // alpha
							}
						}
					}
					break;
				}
				*compatablePixels = dxpixels;
				if ( newPitch ) 
					*newPitch = 4 * width;
			}
		}
		return hr;
	}
#pragma warning( pop )
};

void /*APIENTRY*/ glAlphaFunc (GLenum func, GLclampf ref)
{
	gFakeGL->glAlphaFunc(func, ref);
}

void /*APIENTRY*/ glBegin (GLenum mode)
{
	gFakeGL->glBegin(mode);
}

void /*APIENTRY*/ glBlendFunc (GLenum sfactor, GLenum dfactor)
{
	gFakeGL->glBlendFunc(sfactor, dfactor);
}

void /*APIENTRY*/ glClear (GLbitfield mask)
{
	gFakeGL->glClear(mask);
}

void /*APIENTRY*/ glClearColor (GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha)
{
	gFakeGL->glClearColor(red, green, blue, alpha);
}

// Entry points Vril's GL renderer needs that the original FakeGLx did not
// implement.

void /*APIENTRY*/ glClearDepth (GLclampd depth)
{
	gFakeGL->glClearDepth(depth);
}

void /*APIENTRY*/ glGenTextures (GLsizei n, GLuint *textures)
{
	gFakeGL->glGenTextures(n, textures);
}

void /*APIENTRY*/ glDeleteTextures (GLsizei n, const GLuint *textures)
{
	gFakeGL->glDeleteTextures(n, textures);
}

void /*APIENTRY*/ glFogf (GLenum pname, GLfloat param)
{
	gFakeGL->glFogf(pname, param);
}

void /*APIENTRY*/ glFogi (GLenum pname, GLint param)
{
	gFakeGL->glFogi(pname, param);
}

void /*APIENTRY*/ glFogfv (GLenum pname, const GLfloat *params)
{
	gFakeGL->glFogfv(pname, params);
}

void /*APIENTRY*/ glTexCoord2fv (const GLfloat *v)
{
	gFakeGL->glTexCoord2fv(v);
}

void /*APIENTRY*/ glVertex4fv (const GLfloat *v)
{
	gFakeGL->glVertex4fv(v);
}

void /*APIENTRY*/ glColor3f (GLfloat red, GLfloat green, GLfloat blue)
{
	gFakeGL->glColor3f(red, green, blue);
}

void /*APIENTRY*/ glColor3ubv (const GLubyte *v)
{
	gFakeGL->glColor3ubv(v);
}

void /*APIENTRY*/ glColor4ubv (const GLubyte *v)
{
	gFakeGL->glColor4ubv(v);
}

void /*APIENTRY*/ glColor4f (GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
	gFakeGL->glColor4f(red, green, blue, alpha);
}

void /*APIENTRY*/ glColor4ub (GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha)
{
	gFakeGL->glColor4ub(red, green, blue, alpha);
}

void /*APIENTRY*/ glColor4fv (const GLfloat *v)
{
	gFakeGL->glColor4fv(v);
}

void /*APIENTRY*/ glCullFace (GLenum mode)
{
	gFakeGL->glCullFace(mode);
}

void /*APIENTRY*/ glDepthFunc (GLenum func)
{
	gFakeGL->glDepthFunc(func);
}

void /*APIENTRY*/ glDepthMask (GLboolean flag)
{
	gFakeGL->glDepthMask(flag);
}

void /*APIENTRY*/ glDepthRange (GLclampd zNear, GLclampd zFar)
{
	gFakeGL->glDepthRange(zNear, zFar);
}

void /*APIENTRY*/ glDisable (GLenum cap)
{
	gFakeGL->glDisable(cap);
}

void /*APIENTRY*/ glDrawBuffer (GLenum mode)
{
	gFakeGL->glDrawBuffer(mode);
}

void /*APIENTRY*/ glEnable (GLenum cap)
{
	gFakeGL->glEnable(cap);
}

void /*APIENTRY*/ glEnd (void)
{
	return; // Does nothing
//	gFakeGL->glEnd();
}

void /*APIENTRY*/ glFinish (void)
{
	gFakeGL->glFinish();
}

void /*APIENTRY*/ glFrustum (GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar)
{
	gFakeGL->glFrustum(left, right, bottom, top, zNear, zFar);
}

void /*APIENTRY*/ glGetFloatv (GLenum pname, GLfloat *params)
{
	gFakeGL->glGetFloatv(pname, params);
}

const GLubyte* /*APIENTRY*/ glGetString (GLenum name)
{
	return gFakeGL->glGetString(name);
}

void /*APIENTRY*/ glHint (GLenum target, GLenum mode)
{
	gFakeGL->glHint(target, mode);
}

GLboolean /*APIENTRY*/ glIsEnabled(GLenum cap)
{
	return gFakeGL->glIsEnabled(cap);
}

void /*APIENTRY*/ glLoadIdentity (void)
{
	gFakeGL->glLoadIdentity();
}

void /*APIENTRY*/ glLoadMatrixf (const GLfloat *m)
{
	gFakeGL->glLoadMatrixf(m);
}

void /*APIENTRY*/ glMatrixMode (GLenum mode)
{
	gFakeGL->glMatrixMode(mode);
}

void /*APIENTRY*/  glOrtho (GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar)
{
	gFakeGL->glOrtho(left, right, top, bottom, zNear, zFar);
}

void /*APIENTRY*/ glPolygonMode (GLenum face, GLenum mode)
{
	gFakeGL->glPolygonMode(face, mode);
}

void /*APIENTRY*/ glPopMatrix (void)
{
	gFakeGL->glPopMatrix();
}

void /*APIENTRY*/ glPushMatrix (void)
{
	gFakeGL->glPushMatrix();
}

void /*APIENTRY*/ glReadBuffer (GLenum mode)
{
	gFakeGL->glReadBuffer(mode);
}

void /*APIENTRY*/glReadPixels (GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *pixels)
{
	gFakeGL->glReadPixels(x, y, width, height, format, type, pixels);
}

void /*APIENTRY*/ glRotatef (GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
	gFakeGL->glRotatef(angle, x, y, z);
}

void /*APIENTRY*/ glScalef (GLfloat x, GLfloat y, GLfloat z)
{
	gFakeGL->glScalef(x, y, z);
}

void /*APIENTRY*/ glShadeModel (GLenum mode)
{
	gFakeGL->glShadeModel(mode);
}

void /*APIENTRY*/ glTexCoord2f (GLfloat s, GLfloat t)
{
	gFakeGL->glTexCoord2f(s, t);
}

void /*APIENTRY*/ glTexEnvf (GLenum target, GLenum pname, GLfloat param)
{
	gFakeGL->glTexEnvf(target, pname, param);
}

void /*APIENTRY*/ glTexImage2D (GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
	gFakeGL->glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels);
}

void /*APIENTRY*/ glTexParameterf (GLenum target, GLenum pname, GLfloat param)
{
	gFakeGL->glTexParameterf(target, pname, param);
}

void /*APIENTRY*/ glTexSubImage2D (GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{
	gFakeGL->glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels);
}

void /*APIENTRY*/ glTranslatef (GLfloat x, GLfloat y, GLfloat z)
{
	gFakeGL->glTranslatef(x, y, z);
}

void /*APIENTRY*/ glVertex2f (GLfloat x, GLfloat y)
{
	gFakeGL->glVertex2f(x, y);
}

void /*APIENTRY*/ glVertex3f (GLfloat x, GLfloat y, GLfloat z)
{
	gFakeGL->glVertex3f(x, y, z);
}

void /*APIENTRY*/ glVertex3fv (const GLfloat *v)
{
	gFakeGL->glVertex3fv(v);
}

void /*APIENTRY*/ glViewport (GLint x, GLint y, GLsizei width, GLsizei height)
{
	gFakeGL->glViewport(x, y, width, height);
}

//HDC gHDC;
//HGLRC gHGLRC;

HGLRC /*APIENTRY*/ wglCreateContext(/*maindc*/)
{
	/*return (HGLRC)*/gFakeGL = new FakeGL(/*mainwindow*/);

	// We don't return a handle on XBox
	if(!gFakeGL)
		return (HGLRC)0; 

	return (HGLRC)1;
}

BOOL /*WINAPI*/ wglDeleteContext(/*HGLRC hglrc*/)
{
	FakeGL* pFakeGL = gFakeGL;//(FakeGL*) hglrc;
	delete pFakeGL;
	
    pFakeGL = NULL;
	return true;
}

/*
HGLRC WINAPI wglGetCurrentContext(VOID)
{
	return gHGLRC;
}

HDC   WINAPI wglGetCurrentDC(VOID)
{ 
	return gHDC;
}
*/

void /*APIENTRY*/ glBindTexture(GLenum target, GLuint texture)
{
	gFakeGL->glBindTexture(target, texture);
}

static void /*APIENTRY*/ BindTextureExt(GLenum target, GLuint texture)
{
	gFakeGL->glBindTexture(target, texture);
}

static void /*APIENTRY*/ MTexCoord2fSGIS(GLenum target, GLfloat s, GLfloat t)
{
	gFakeGL->glMTexCoord2fSGIS(target, s, t);
}

static void /*APIENTRY*/ SelectTextureSGIS(GLenum target)
{
	gFakeGL->glSelectTextureSGIS(target);
}

// Type cast unsafe conversion from 
#pragma warning( push )
#pragma warning( disable : 4191)

PROC /*APIENTRY*/ wglGetProcAddress(LPCSTR s)
{
	static LPCSTR kBindTextureEXT = "glBindTextureEXT";
	static LPCSTR kMTexCoord2fSGIS = "glMTexCoord2fSGIS"; // Multitexture
	static LPCSTR kSelectTextureSGIS = "glSelectTextureSGIS";
	if ( strncmp(s, kBindTextureEXT, sizeof(kBindTextureEXT)-1) == 0)
	{
		return (PROC) BindTextureExt;
	}
	else if ( strncmp(s, kMTexCoord2fSGIS, sizeof(kMTexCoord2fSGIS)-1) == 0)
	{
		return (PROC) MTexCoord2fSGIS;
	}
	else if ( strncmp(s, kSelectTextureSGIS, sizeof(kSelectTextureSGIS)-1) == 0)
	{
		return (PROC) SelectTextureSGIS;
	}
	// LocalDebugBreak();
	return 0;
}

#pragma warning( pop )

BOOL /*WINAPI*/ wglMakeCurrent(/*HDC hdc, HGLRC hglrc*/)
{
	// Pointer assigned in CreateContext
	/* 
	gHDC = hdc;
	gHGLRC = hglrc;
	gFakeGL = (FakeGL*) hglrc;
	*/
	if(!gFakeGL)
		return FALSE;

	return TRUE;
}

void d3dEvictTextures()
{
	gFakeGL->EvictTextures();
}

int d3dIsResolutionHD()
{	
	// Check if we have component cables
	if((XGetAVPack() == XC_AV_PACK_HDTV) && (XGetVideoFlags() & XC_VIDEO_FLAGS_HDTV_720p))
		return TRUE;

	return FALSE;
}

void d3dSetMode(int width, int height, int bpp, int zbpp, int vmode)
{
	gWidth = width;
	gHeight = height;
	gVideoMode = vmode;
}

void /*WINAPI*/ FakeSwapBuffers()
{
	if (!gFakeGL)
		return;

	gFakeGL->SwapBuffers();
}

void d3dSetGammaRamp(const unsigned char* gammaTable)
{
	// Guarded like FakeSwapBuffers above. This is now called from
	// VID_ShiftPalette on every palette change, so it is no longer only
	// reachable from code that already knows the device exists.
	if (!gFakeGL)
		return;

	gFakeGL->SetGammaRamp(gammaTable);
}

void d3dRestoreGammaRamp(void)
{
	if (!gFakeGL)
		return;

	gFakeGL->RestoreGammaRamp();
}

// The transforms in force for the FIRST draw of the last frame - that is the
// world. Reading them at the end of a frame only ever shows the 2D ortho matrix
// the HUD leaves behind, which says nothing about why the 3D scene is invisible.
void d3dGetMatrices(float *world, float *view, float *proj)
{
	if (world) memcpy(world, g_firstWorld, sizeof(g_firstWorld));
	if (view)  memcpy(view,  g_firstView,  sizeof(g_firstView));
	if (proj)  memcpy(proj,  g_firstProj,  sizeof(g_firstProj));
}

void d3dGetDrawStats(unsigned *calls, unsigned *prims, unsigned *fails)
{
	if (calls) *calls = g_lastDrawCalls;
	if (prims) *prims = g_lastDrawPrims;
	if (fails) *fails = g_lastDrawFails;
}

void d3dSetCullModeOverride(int mode)
{
	g_cullModeOverride = mode;
}

void d3dSetDisableAlphaTest(int disable)
{
	g_disableAlphaTest = disable != 0;
}

void d3dInitSetForce16BitTextures(int force16bitTextures)
{
	// Called before gFakeGL exits. That's why we set a global
	g_force16bitTextures = force16bitTextures != 0; 
}

void d3dHint_GenerateMipMaps(int value)
{
	gFakeGL->Hint_GenerateMipMaps(value);
}

float d3dGetD3DDriverVersion()
{
	return 0.81f;
}
