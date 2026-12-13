/* Original vector outlines for the large clock, in em units. */
static GpPath *clock_vector_glyph(wchar_t ch, float size) {
  if (ch < L'0' || ch > L'9') return NULL;
  GpPath *p = NULL;
  if (GdipCreatePath(FillModeAlternate, &p) != Ok || !p) return NULL;
  float x = 0, y = 0;
#define MOVE(a,b) do { GdipStartPathFigure(p); x=(a); y=(b); } while (0)
#define LINE(a,b) do { GdipAddPathLine(p,x*size,y*size,(a)*size,(b)*size); x=(a); y=(b); } while (0)
#define CURVE(a,b,c,d,e,f) do { GdipAddPathBezier(p,x*size,y*size,(a)*size,(b)*size,(c)*size,(d)*size,(e)*size,(f)*size); x=(e); y=(f); } while (0)
#define CLOSE() GdipClosePathFigure(p)
  if (ch == L'0') {
    add_round_rect(p,.075f*size,.025f*size,.64f*size,.95f*size,.30f*size);
    add_round_rect(p,.25f*size,.20f*size,.29f*size,.60f*size,.14f*size);
  } else if (ch == L'1') {
    MOVE(.08f,.245f);
    CURVE(.08f,.22f,.09f,.20f,.115f,.185f);
    LINE(.32f,.045f); CURVE(.34f,.03f,.355f,.025f,.38f,.025f);
    LINE(.495f,.025f); CURVE(.525f,.025f,.535f,.04f,.535f,.07f);
    LINE(.535f,.93f); CURVE(.535f,.96f,.525f,.975f,.495f,.975f);
    LINE(.395f,.975f); CURVE(.365f,.975f,.355f,.96f,.355f,.93f);
    LINE(.355f,.24f); LINE(.155f,.37f);
    CURVE(.12f,.395f,.08f,.37f,.08f,.335f); CLOSE();
  } else if (ch == L'2') {
    MOVE(.085f,.295f);
    CURVE(.085f,.125f,.20f,.025f,.39f,.025f);
    CURVE(.58f,.025f,.705f,.12f,.705f,.285f);
    CURVE(.705f,.43f,.61f,.525f,.48f,.64f);
    CURVE(.405f,.705f,.34f,.78f,.32f,.825f);
    LINE(.71f,.825f); CURVE(.74f,.825f,.75f,.835f,.75f,.865f);
    LINE(.75f,.935f); CURVE(.75f,.965f,.74f,.975f,.71f,.975f);
    LINE(.125f,.975f); CURVE(.095f,.975f,.085f,.965f,.085f,.935f);
    LINE(.085f,.87f); CURVE(.085f,.735f,.20f,.62f,.36f,.48f);
    CURVE(.485f,.37f,.55f,.325f,.55f,.275f);
    CURVE(.55f,.215f,.50f,.18f,.39f,.18f);
    CURVE(.30f,.18f,.24f,.22f,.24f,.295f);
    CURVE(.24f,.32f,.23f,.33f,.205f,.33f);
    LINE(.12f,.33f); CURVE(.095f,.33f,.085f,.32f,.085f,.295f); CLOSE();
  } else if (ch == L'3') {
    MOVE(.075f,.255f);
    CURVE(.09f,.11f,.20f,.025f,.39f,.025f);
    CURVE(.59f,.025f,.705f,.12f,.705f,.275f);
    CURVE(.705f,.38f,.65f,.455f,.56f,.50f);
    CURVE(.65f,.545f,.705f,.62f,.705f,.725f);
    CURVE(.705f,.88f,.59f,.975f,.39f,.975f);
    CURVE(.20f,.975f,.09f,.89f,.075f,.745f);
    CURVE(.072f,.72f,.082f,.71f,.108f,.71f); LINE(.215f,.71f);
    CURVE(.238f,.71f,.247f,.72f,.25f,.745f);
    CURVE(.26f,.795f,.31f,.805f,.39f,.805f);
    CURVE(.48f,.805f,.53f,.78f,.53f,.71f);
    CURVE(.53f,.625f,.475f,.585f,.38f,.585f); LINE(.32f,.585f);
    CURVE(.29f,.585f,.28f,.575f,.28f,.545f); LINE(.28f,.455f);
    CURVE(.28f,.425f,.29f,.415f,.32f,.415f); LINE(.38f,.415f);
    CURVE(.475f,.415f,.53f,.375f,.53f,.29f);
    CURVE(.53f,.22f,.48f,.195f,.39f,.195f);
    CURVE(.31f,.195f,.26f,.205f,.25f,.255f);
    CURVE(.247f,.28f,.238f,.29f,.215f,.29f); LINE(.108f,.29f);
    CURVE(.082f,.29f,.072f,.28f,.075f,.255f); CLOSE();
  } else if (ch == L'4') {
    MOVE(.44f,.025f); LINE(.60f,.025f); CURVE(.63f,.025f,.64f,.04f,.64f,.07f);
    LINE(.64f,.605f); LINE(.71f,.605f); CURVE(.74f,.605f,.75f,.615f,.75f,.645f);
    LINE(.75f,.73f); CURVE(.75f,.76f,.74f,.78f,.71f,.78f); LINE(.64f,.78f);
    LINE(.64f,.935f); CURVE(.64f,.965f,.63f,.975f,.60f,.975f); LINE(.50f,.975f);
    CURVE(.47f,.975f,.46f,.965f,.46f,.935f); LINE(.46f,.78f); LINE(.08f,.78f);
    CURVE(.05f,.78f,.04f,.76f,.04f,.73f); LINE(.04f,.63f);
    CURVE(.04f,.615f,.045f,.60f,.055f,.585f); LINE(.405f,.045f);
    CURVE(.415f,.03f,.425f,.025f,.44f,.025f); CLOSE();
    MOVE(.24f,.605f); LINE(.46f,.605f); LINE(.46f,.27f); CLOSE();
  } else if (ch == L'5') {
    MOVE(.18f,.025f); LINE(.66f,.025f); CURVE(.69f,.025f,.70f,.04f,.70f,.07f);
    LINE(.70f,.16f); CURVE(.70f,.19f,.69f,.20f,.66f,.20f); LINE(.29f,.20f);
    LINE(.27f,.40f); CURVE(.32f,.37f,.38f,.355f,.43f,.355f);
    CURVE(.61f,.355f,.705f,.47f,.705f,.66f);
    CURVE(.705f,.86f,.59f,.975f,.39f,.975f);
    CURVE(.20f,.975f,.09f,.89f,.075f,.745f);
    CURVE(.072f,.72f,.082f,.71f,.108f,.71f); LINE(.215f,.71f);
    CURVE(.238f,.71f,.247f,.72f,.25f,.745f);
    CURVE(.26f,.795f,.31f,.815f,.39f,.815f);
    CURVE(.49f,.815f,.55f,.77f,.55f,.665f);
    CURVE(.55f,.565f,.49f,.51f,.39f,.51f);
    CURVE(.33f,.515f,.29f,.535f,.26f,.565f);
    CURVE(.25f,.575f,.24f,.58f,.22f,.575f); LINE(.12f,.555f);
    CURVE(.095f,.55f,.09f,.535f,.093f,.51f); LINE(.14f,.07f);
    CURVE(.143f,.04f,.15f,.025f,.18f,.025f); CLOSE();
  } else if (ch == L'7') {
    MOVE(.115f,.025f); LINE(.675f,.025f); CURVE(.705f,.025f,.715f,.04f,.715f,.07f);
    LINE(.715f,.16f); CURVE(.715f,.18f,.71f,.195f,.705f,.21f);
    LINE(.40f,.94f); CURVE(.39f,.965f,.38f,.975f,.35f,.975f); LINE(.235f,.975f);
    CURVE(.205f,.975f,.195f,.96f,.207f,.93f); LINE(.52f,.20f); LINE(.115f,.20f);
    CURVE(.085f,.20f,.075f,.19f,.075f,.16f); LINE(.075f,.07f);
    CURVE(.075f,.04f,.085f,.025f,.115f,.025f); CLOSE();
  } else if (ch == L'8') {
    MOVE(.395f,.025f);
    CURVE(.59f,.025f,.705f,.12f,.705f,.275f);
    CURVE(.705f,.38f,.65f,.455f,.56f,.50f);
    CURVE(.65f,.545f,.705f,.62f,.705f,.725f);
    CURVE(.705f,.88f,.59f,.975f,.395f,.975f);
    CURVE(.20f,.975f,.085f,.88f,.085f,.725f);
    CURVE(.085f,.62f,.14f,.545f,.23f,.50f);
    CURVE(.14f,.455f,.085f,.38f,.085f,.275f);
    CURVE(.085f,.12f,.20f,.025f,.395f,.025f); CLOSE();
    add_round_rect(p,.255f*size,.195f*size,.28f*size,.22f*size,.11f*size);
    add_round_rect(p,.255f*size,.585f*size,.28f*size,.22f*size,.11f*size);
  } else {
    /* One smooth 9 outline; the matching 6 is its half-turn. */
    MOVE(.075f,.335f); CURVE(.075f,.13f,.19f,.025f,.39f,.025f);
    CURVE(.60f,.025f,.715f,.16f,.715f,.43f);
    CURVE(.715f,.78f,.60f,.975f,.39f,.975f);
    CURVE(.20f,.975f,.09f,.89f,.075f,.745f);
    CURVE(.072f,.72f,.082f,.71f,.108f,.71f); LINE(.215f,.71f);
    CURVE(.238f,.71f,.247f,.72f,.25f,.745f);
    CURVE(.26f,.795f,.31f,.815f,.39f,.815f);
    CURVE(.49f,.815f,.54f,.78f,.54f,.70f);
    CURVE(.54f,.67f,.52f,.65f,.49f,.65f);
    LINE(.39f,.65f);
    CURVE(.19f,.65f,.075f,.54f,.075f,.335f); CLOSE();
    add_round_rect(p,.25f*size,.19f*size,.29f*size,.30f*size,.145f*size);
    if (ch == L'6') {
      GpMatrix *flip = NULL;
      if (GdipCreateMatrix2(-1,0,0,-1,.79f*size,size,&flip) == Ok && flip) {
        GdipTransformPath(p,flip); GdipDeleteMatrix(flip);
      }
    }
  }
#undef MOVE
#undef LINE
#undef CURVE
#undef CLOSE
  return p;
}
