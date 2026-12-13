/* Independent monoline clock design. Coordinates are relative to digit height. */
static GpPath *clock_stroke_glyph(wchar_t ch, float size, float width) {
  if (ch < L'0' || ch > L'9') return NULL;
  GpPath *p = NULL;
  if (GdipCreatePath(FillModeWinding, &p) != Ok || !p) return NULL;
  float x=0,y=0;
#define MOVE(a,b) do { GdipStartPathFigure(p); x=(a); y=(b); } while (0)
#define LINE(a,b) do { GdipAddPathLine(p,x*size,y*size,(a)*size,(b)*size); x=(a); y=(b); } while (0)
#define CURVE(a,b,c,d,e,f) do { GdipAddPathBezier(p,x*size,y*size,(a)*size,(b)*size,(c)*size,(d)*size,(e)*size,(f)*size); x=(e); y=(f); } while (0)
#define CLOSE() GdipClosePathFigure(p)
  if (ch == L'0') {
    add_round_rect(p,.15f*size,.08f*size,.49f*size,.84f*size,.235f*size);
  } else if (ch == L'1') {
    MOVE(.14f,.25f); LINE(.44f,.08f); LINE(.44f,.92f);
  } else if (ch == L'2') {
    MOVE(.14f,.30f); CURVE(.14f,.17f,.24f,.10f,.39f,.10f);
    CURVE(.54f,.10f,.64f,.18f,.64f,.31f);
    CURVE(.64f,.41f,.54f,.50f,.41f,.61f);
    CURVE(.28f,.72f,.15f,.79f,.15f,.90f); LINE(.70f,.90f);
  } else if (ch == L'3') {
    MOVE(.14f,.25f); CURVE(.16f,.14f,.25f,.08f,.39f,.08f);
    CURVE(.54f,.08f,.64f,.16f,.64f,.29f);
    CURVE(.64f,.43f,.54f,.50f,.39f,.50f);
    CURVE(.54f,.50f,.64f,.57f,.64f,.71f);
    CURVE(.64f,.84f,.54f,.92f,.39f,.92f);
    CURVE(.25f,.92f,.16f,.86f,.14f,.75f);
    MOVE(.39f,.50f); LINE(.30f,.50f);
  } else if (ch == L'4') {
    MOVE(.55f,.92f); LINE(.55f,.08f); LINE(.12f,.66f); LINE(.69f,.66f);
  } else if (ch == L'5') {
    MOVE(.64f,.08f); LINE(.20f,.08f); LINE(.17f,.49f);
    CURVE(.23f,.45f,.31f,.43f,.39f,.43f);
    CURVE(.55f,.43f,.64f,.52f,.64f,.67f);
    CURVE(.64f,.83f,.54f,.92f,.39f,.92f);
    CURVE(.25f,.92f,.16f,.86f,.14f,.75f);
  } else if (ch == L'7') {
    MOVE(.14f,.08f); LINE(.64f,.08f); LINE(.29f,.92f);
  } else if (ch == L'8') {
    MOVE(.395f,.08f); CURVE(.24f,.08f,.16f,.16f,.16f,.29f);
    CURVE(.16f,.42f,.25f,.50f,.395f,.50f);
    CURVE(.54f,.50f,.63f,.42f,.63f,.29f);
    CURVE(.63f,.16f,.55f,.08f,.395f,.08f); CLOSE();
    MOVE(.395f,.50f); CURVE(.25f,.50f,.16f,.58f,.16f,.71f);
    CURVE(.16f,.84f,.24f,.92f,.395f,.92f);
    CURVE(.55f,.92f,.63f,.84f,.63f,.71f);
    CURVE(.63f,.58f,.54f,.50f,.395f,.50f); CLOSE();
  } else {
    /* A rounded bowl joins the stem at its tangent, with no ink trap. */
    MOVE(.395f,.10f); CURVE(.53f,.10f,.635f,.20f,.635f,.335f);
    CURVE(.635f,.47f,.53f,.57f,.395f,.57f);
    CURVE(.26f,.57f,.155f,.47f,.155f,.335f);
    CURVE(.155f,.20f,.26f,.10f,.395f,.10f); CLOSE();
    MOVE(.635f,.335f); LINE(.635f,.62f);
    CURVE(.635f,.81f,.54f,.90f,.395f,.90f);
    CURVE(.26f,.90f,.16f,.84f,.155f,.75f);
    if (ch == L'6') {
      GpMatrix *flip=NULL;
      if (GdipCreateMatrix2(-1,0,0,-1,.79f*size,size,&flip)==Ok && flip) {
        GdipTransformPath(p,flip); GdipDeleteMatrix(flip);
      }
    }
  }
#undef MOVE
#undef LINE
#undef CURVE
#undef CLOSE
  GpPen *pen=NULL;
  if (GdipCreatePen1(0xffffffff,width*size,UnitPixel,&pen)!=Ok || !pen) {
    GdipDeletePath(p); return NULL;
  }
  GdipSetPenLineJoin(pen,LineJoinRound);
  GdipSetPenStartCap(pen,LineCapFlat);
  GdipSetPenEndCap(pen,LineCapFlat);
  GpStatus status=GdipWidenPath(p,pen,NULL,0.15f);
  GdipDeletePen(pen);
  if (status!=Ok) { GdipDeletePath(p); return NULL; }
  return p;
}
