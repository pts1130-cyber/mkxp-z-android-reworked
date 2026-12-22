/*
** sprite.h
**
** This file is part of mkxp.
**
** Copyright (C) 2013 Jonas Kulla <Nyocurio@gmail.com>
**
** mkxp is free software: you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation, either version 2 of the License, or
** (at your option) any later version.
**
** mkxp is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef SPRITE_H
#define SPRITE_H

#include "scene.h"
#include "flashable.h"
#include "disposable.h"
#include "viewport.h"
#include "util.h"

class Bitmap;
class ARCShader;
struct Color;
struct Tone;
struct Rect;

struct SpritePrivate;

class Sprite : public ViewportElement, public Flashable, public Disposable
{
public:
	Sprite(Viewport *viewport = 0);
	~Sprite();

	int getWidth()  const;
	int getHeight() const;

	void update();

	DECL_ATTR( Bitmap,      Bitmap* )
	DECL_ATTR( SrcRect,     Rect&   )
	DECL_ATTR( X,           int     )
	DECL_ATTR( Y,           int     )
	DECL_ATTR( OX,          int     )
	DECL_ATTR( OY,          int     )
	DECL_ATTR( ZoomX,       float   )
	DECL_ATTR( ZoomY,       float   )
	DECL_ATTR( Angle,       float   )
	DECL_ATTR( Mirror,      bool    )
	DECL_ATTR( BushDepth,   int     )
	DECL_ATTR( BushOpacity, int     )
	DECL_ATTR( Opacity,     int     )
	DECL_ATTR( BlendType,   int     )
	DECL_ATTR( Color,       Color&  )
	DECL_ATTR( Tone,        Tone&   )
    DECL_ATTR( Pattern,     Bitmap* )
    DECL_ATTR( PatternBlendType, int)
    DECL_ATTR( PatternTile, bool    )
    DECL_ATTR( PatternOpacity, int  )
    DECL_ATTR( PatternScrollX, int  )
    DECL_ATTR( PatternScrollY, int  )
    DECL_ATTR( PatternZoomX, float  )
    DECL_ATTR( PatternZoomY, float  )
    DECL_ATTR( Invert,      bool    )
	DECL_ATTR( Shader,      ARCShader* )
	DECL_ATTR( ShaderPad,   int     )
	DECL_ATTR( MaterialMap,  Bitmap* )
	DECL_ATTR( MaterialEnv,  Bitmap* )
	DECL_ATTR( MaterialRamp, Bitmap* )
	DECL_ATTR( MaterialMode, int     )
	DECL_ATTR( MaterialRect, Rect&   )
	DECL_ATTR( WaveAmp,     int     )
	DECL_ATTR( WaveLength,  int     )
	DECL_ATTR( WaveSpeed,   int     )
	DECL_ATTR( WavePhase,   float   )

	enum { MaterialParamCount = 20 };
	float getMaterialParam(int index) const;
	void setMaterialParams(const float *values, int count);
	static bool materialAvailable();

	enum { MeshMaxCells = 64 };
	void setMeshGrid(int cols, int rows);
	int getMeshCols() const;
	int getMeshRows() const;
	int getMeshVertexCount() const;
	void setMeshOffsets(const float *values, int count);
	void setMeshUVOffsets(const float *values, int count);
	bool hasMeshUVOffsets() const;
	float getMeshOffset(int index, bool uv) const;
	enum { MeshMaxDot = 4 };
	void setMeshDot(int value);
	int getMeshDot() const;
	enum { PixelUpscaleMaxDot = 16 };
	void setPixelUpscale(float value);
	float getPixelUpscale() const;
	static bool pixelUpscaleAvailable();
	/* 1 = EPX twice (default), 2 = xBR-lv2 */
	enum { PixelUpscaleRules = 2 };
	void setPixelUpscaleRule(int value);
	int getPixelUpscaleRule() const;

	/* While on, x and y keep their fraction and are drawn there unrounded */
	bool isSubpixel() const { return subpixel; }
	void setSubpixel(bool value);
	double getXF() const;
	double getYF() const;
	void setXF(double value);
	void setYF(double value);

	void initDynAttribs();

private:
	SpritePrivate *p;
	bool subpixel;

	void draw();
	void onGeometryChange(const Scene::Geometry &);

	void releaseResources();
	const char *klassName() const { return "sprite"; }

	ABOUT_TO_ACCESS_DISP
};

#endif // SPRITE_H
