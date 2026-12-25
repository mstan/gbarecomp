#pragma once

// Hardware primitives from immutable raster history and captured presentation
// policy. No hardware layer is CPU-composited before this shader runs.
// The shared compiler supplies the desktop/ES version, precision and output.
inline constexpr const char* gba_native_fragment_source=R"GLSL(
uniform usampler2D vram_plane, raster_plane;
uniform sampler2D grading, window_plane;
uniform isampler2D policy_plane, metadata;
uniform int graded, scale, view_width, window_pass;
uniform int previous_weight;
int row_id, native_y, native_left, row_flags, physical_x, sub_x, sub_y;
uint byte_at(int offset) { return texelFetch(raster_plane,ivec2(offset,row_id),0).r; }
int half_at(int offset) { return int(byte_at(offset)|(byte_at(offset+1)<<8u)); }
int signed_half(int offset) { int v=half_at(offset);return v>=32768?v-65536:v; }
int reference_at(int offset) {
    int v=half_at(offset)|((half_at(offset+2)&4095)<<16);
    return v>=134217728?v-268435456:v;
}
uint vram(int offset) {
    if(offset<0 || offset>=98304)return 0u;
    return texelFetch(vram_plane,ivec2(offset&255,offset>>8),0).r;
}
uint vhalf(int offset) { return vram(offset)|(vram(offset+1)<<8u); }
uint palette(int index) { return uint(half_at(1120+index*2)); }
int floor_div(int v,int d) { return v>=0?v/d:-((-v+d-1)/d); }
int floor256(int v) { return floor_div(v,256); }
// GLSL leaves integer remainder with a negative operand undefined.
int modulo(int v,int d) { return v-floor_div(v,d)*d; }
// Authored values live in lines of view_width texels, seven to a texture row.
// Metadata names each slot's line. Line 0 means none: the plain screen grid.
ivec4 policy_at(int slot,int x,int row) {
    int line=texelFetch(metadata,ivec2(137+slot/4,row),0)[slot%4];
    int hx=x-native_left;
    if(line==0)return slot<4?ivec4(hx,native_y,0,0):(slot==4?ivec4(hx,hx,0,0):ivec4(0));
    --line;
    ivec4 value=texelFetch(policy_plane,ivec2((line%7)*view_width+x,line/7),0);
    if(slot<4 && (value.z&64)!=0)value.y=native_y;
    return value;
}
ivec4 policy(int slot,int x) { return policy_at(slot,x,row_id); }
ivec4 meta(int slot) { return texelFetch(metadata,ivec2(slot,row_id),0); }
// Color-effect selection and OBJ-layer merging mirror src/gba/gba_blend.h:
// t1 = BLDCNT 1st target inside an effect window; semi = semi-transparent OBJ.
// The OBJ layer offers only its frontmost pixel, never a hidden OBJ beneath.
struct Pixel { uint color; int key,layer; bool t1,t2,valid,semi; };
Pixel empty_pixel() { return Pixel(0u,2147483647,5,false,false,false,false); }
void insert_pixel(inout Pixel top,inout Pixel second,Pixel candidate) {
    if(!candidate.valid)return;
    if(candidate.layer==4 && top.layer==4){if(candidate.key<top.key)top=candidate;return;}
    if(candidate.key<top.key){second=top;top=candidate;}
    else if(candidate.key<second.key)second=candidate;
}
// Sample the same position in the sprite and map at any display phase.
// The linked presenter retains its half-frame weight by default.
int displacement(int delta,int subpixel) {
    return floor_div(delta*previous_weight + ((2*subpixel+1)*32768)/scale,65536);
}
// 0: outside the OBJ, 1: transparent texel inside its area, 2: opaque texel.
int object_pixel(int index,int x,int y,int dispcnt,bool stencil,out uint color,out int mode,out int key) {
    int base=96+index*8;
    int a0=half_at(base),a1=half_at(base+2),a2=half_at(base+4);
    bool affine=(a0&256)!=0,doubled=(a0&512)!=0;
    mode=(a0>>10)&3;key=((a2>>10)&3)*256+index;
    if((!affine && doubled) || mode==3)return 0;
    int shape=(a0>>14)&3,size=(a1>>14)&3;
    if(shape==3)return 0;
    const ivec2 shapes[12]=ivec2[12](
        ivec2(8,8),ivec2(16,16),ivec2(32,32),ivec2(64,64),
        ivec2(16,8),ivec2(32,8),ivec2(32,16),ivec2(64,32),
        ivec2(8,16),ivec2(8,32),ivec2(16,32),ivec2(32,64));
    ivec2 dimensions=shapes[shape*4+size];
    int sx=a1&511,sy=a0&255;
    if((sx&256)!=0)sx-=512;if(sy>=160)sy-=256;
    int tile=a2&1023;
    if((dispcnt&7)>=3 && tile<512)return 0;
    int object_scale=256;
    if(!stencil) {
        ivec4 placement=meta(index);int flags=placement.w;
        if((flags&1)!=0) {
            if((flags&2)==0)return 0;
            sx=placement.x;sy=placement.y;object_scale=placement.z;
        }
        if((flags&16)!=0) {
            x+=displacement(16-((flags>>5)&31),sub_x);
            y+=displacement(16-((flags>>10)&31),sub_y);
        }
        if((native_y<0 || native_y>=160) && (flags&4)==0)return 0;
        if((row_flags&8)!=0 && (x<0 || x>=240))return 0;
        if((flags&8)!=0)x=modulo(x,240);
    }
    ivec2 point=ivec2(x-sx,y-sy);
    if(affine) {
        ivec2 bounds=dimensions*(doubled?2:1);
        if(any(lessThan(point,ivec2(0))) || any(greaterThanEqual(point,bounds)))return 0;
        if((a0&4096)!=0) {
            int mosaic=half_at(76),mx=((mosaic>>8)&15)+1,my=((mosaic>>12)&15)+1;
            point=clamp(ivec2(floor_div(x,mx)*mx-sx,floor_div(y,my)*my-sy),ivec2(0),bounds-ivec2(1));
        }
        ivec2 delta=point-bounds/2;
        int group=96+((a1>>9)&31)*32;
        point=ivec2(floor256(signed_half(group+6)*delta.x+signed_half(group+14)*delta.y),
                    floor256(signed_half(group+22)*delta.x+signed_half(group+30)*delta.y))+dimensions/2;
    } else {
        ivec2 bounds=max(ivec2(1),(dimensions*object_scale+ivec2(128))/256);
        if(any(lessThan(point,ivec2(0))) || any(greaterThanEqual(point,bounds)))return 0;
        if((a0&4096)!=0) {
            int mosaic=half_at(76),mx=((mosaic>>8)&15)+1,my=((mosaic>>12)&15)+1;
            point=clamp(ivec2(floor_div(x,mx)*mx-sx,floor_div(y,my)*my-sy),ivec2(0),bounds-ivec2(1));
        }
        point=((point*2+ivec2(1))*dimensions)/(bounds*2);
        if((a1&4096)!=0)point.x=dimensions.x-1-point.x;
        if((a1&8192)!=0)point.y=dimensions.y-1-point.y;
    }
    if(any(lessThan(point,ivec2(0))) || any(greaterThanEqual(point,dimensions)))return 0;
    bool color256=(a0&8192)!=0;
    ivec2 cell=point/8,within=point&ivec2(7);
    if((dispcnt&64)!=0)tile+=(cell.y*(dimensions.x/8)+cell.x)*(color256?2:1);
    else tile+=cell.y*32+cell.x*(color256?2:1);
    int offset=65536+tile*32+within.y*(color256?8:4)+(color256?within.x:within.x/2);
    if(offset>=98304)return 0;
    uint index_value=vram(offset);
    if(!color256)index_value=(index_value>>uint((within.x&1)*4))&15u;
    if(index_value==0u)return 1;
    if(!color256)index_value|=uint((a2>>12)&15)<<4u;
    color=palette(256+int(index_value));return 2;
}
bool in_window(int coordinate,int value,int limit) {
    int first=(value>>8)&255,last=value&255;
    if(last>limit || first>last)last=limit;
    return coordinate>=first && coordinate<last;
}
ivec3 channels(uint c) { return ivec3(int(c&31u),int((c>>5u)&31u),int((c>>10u)&31u)); }
uint affine_index(int character,int screen,int size,int x,int y) {
    int offset=screen+(y/8)*(size/8)+x/8;
    if(offset<0 || offset>=98304)return 0u;
    return vram(character+int(vram(offset))*64+(y&7)*8+(x&7));
}
bool background(int layer,int x,int y,int dispcnt,out uint color,out int key) {
    int mode=dispcnt&7,cnt=half_at(8+layer*2);
    key=(cnt&3)*256+128+layer;
    if((dispcnt&(256<<layer))==0)return false;
    int character=((cnt>>2)&3)*16384,screen=((cnt>>8)&31)*2048;
    ivec4 background_sample=policy(layer,physical_x);
    if((background_sample.z&1)!=0)return false;
    x=background_sample.x;y=background_sample.y;
    if((cnt&64)!=0) {
        int mosaic=half_at(76),mx=(mosaic&15)+1,my=((mosaic>>4)&15)+1;
        x=floor_div(x,mx)*mx;y=floor_div(y,my)*my;
    }
    if(mode==0 || (mode==1 && layer<2)) {
        int size=(cnt>>14)&3,width=(size&1)!=0?512:256,height=(size&2)!=0?512:256;
        int scroll=half_at(16+layer*4)&511;
        int expanded=meta(128).w;
        bool world=(expanded&(1<<layer))!=0;
        if (world) {
            ivec4 camera=meta(134);
            x-=camera.x;
            if (x<camera.y || x>=camera.z) {
                // At extreme aspects a complete map can be narrower than
                // the window. Continue only its outer terrain band, never
                // wrap to the opposite wall or repeat any objects.
                if (camera.z-camera.y<512) return false;
                // Repeat only the edge tile. Its neighbor may be a wall.
                x=x<camera.y ? camera.y+((x-camera.y)&7) : camera.z-8+((x-camera.z)&7);
            }
        } else if (expanded!=0 && (x<0 || x>=240)) return false;
        int dx=displacement(meta(135)[layer],sub_x),dy=displacement(meta(136)[layer],sub_y);
        // An authored margin carries a tile entry per screen sample. Move
        // that lookup with the pixel, including crossings of the native edge.
        // Otherwise the first column of a tile can come from its neighbor.
        if((row_flags&4)!=0 && (dx!=0 || dy!=0) && (background_sample.z&2)==0) {
            int px=clamp(physical_x+dx,0,view_width-1);
            int py=clamp(row_id+dy,0,textureSize(metadata,0).y-1);
            ivec4 shifted=policy_at(layer,px,py);
            if(((background_sample.z|shifted.z)&8)!=0) {
                if((shifted.z&1)!=0)return false;
                background_sample=shifted;
                dx=px-physical_x;
                dy=py-row_id;
            }
        }
        int tx=(x+scroll+dx)&(width-1);
        int ty=(y+(half_at(18+layer*4)&511)+dy)&(height-1);
        int cx=tx/8,cy=ty/8;
        int offset=screen+((cx/32)+(cy/32)*(width/256))*2048+((cy&31)*32+(cx&31))*2;
        if(offset+1>=98304)return false;
        int entry=(background_sample.z&8)!=0?background_sample.w:int(vhalf(offset));
        int px=tx&7,py=ty&7;
        if((entry&1024)!=0)px=7-px;if((entry&2048)!=0)py=7-py;
        bool color256=(cnt&128)!=0;
        offset=character+(entry&1023)*(color256?64:32)+py*(color256?8:4)+(color256?px:px/2);
        uint index_value=vram(offset);
        if(!color256)index_value=(index_value>>uint((px&1)*4))&15u;
        if(index_value==0u)return false;
        if(!color256)index_value|=uint((entry>>12)&15)<<4u;
        color=palette(int(index_value));return true;
    }
    bool affine=(mode==1 && layer==2) || (mode==2 && layer>=2);
    bool bitmap=mode>=3 && mode<=5 && layer==2;
    if((!affine && !bitmap) || native_y<0 || native_y>=160)return false;
    int base=32+(layer-2)*16;
    int u=reference_at(base+8)+y*signed_half(base+2)+x*signed_half(base);
    int v=reference_at(base+12)+y*signed_half(base+6)+x*signed_half(base+4);
    ivec4 affine_flags=meta(133);
    int flags=layer==2?affine_flags.x:affine_flags.y;
    if(affine && (flags&1)!=0 && scale>1) {
        ivec4 a=meta(129+(layer-2)*2),d=meta(130+(layer-2)*2);
        int pa=a.z+d.z*sub_y/scale,pc=a.w+d.w*sub_y/scale;
        u=a.x+d.x*sub_y/scale+(physical_x-native_left)*pa+pa*sub_x/scale;
        v=a.y+d.y*sub_y/scale+(physical_x-native_left)*pc+pc*sub_x/scale;
    }
    int tx=floor256(u),ty=floor256(v);
    if(affine) {
        int size=128<<((cnt>>14)&3);
        if((cnt&8192)!=0){tx&=size-1;ty&=size-1;}
        else if(tx<0 || ty<0 || tx>=size || ty>=size)return false;
        uint index_value=affine_index(character,screen,size,tx,ty);
        if(index_value==0u)return false;
        color=palette(int(index_value));
        bool filtering=(flags&2)!=0;
        if((flags&1)!=0 && scale>1)filtering=(flags&4)!=0;
        if(filtering) {
            int x1=tx+1,y1=ty+1;
            if((cnt&8192)!=0){x1&=size-1;y1&=size-1;}
            else if(x1>=size || y1>=size)return true;
            uint c10=affine_index(character,screen,size,x1,ty),c01=affine_index(character,screen,size,tx,y1),c11=affine_index(character,screen,size,x1,y1);
            if(c10!=0u && c01!=0u && c11!=0u) {
                int fx=u&255,fy=v&255;
                ivec3 sum=channels(color)*((256-fx)*(256-fy))+channels(palette(int(c10)))*(fx*(256-fy))+
                    channels(palette(int(c01)))*((256-fx)*fy)+channels(palette(int(c11)))*(fx*fy);
                ivec3 c=(sum+ivec3(32768))>>16;color=uint(c.x|(c.y<<5)|(c.z<<10));
            }
        }
        return true;
    }
    int width=mode==5?160:240,height=mode==5?128:160;
    if(tx<0 || ty<0 || tx>=width || ty>=height)return false;
    int offset=(mode!=3 && (dispcnt&16)!=0?40960:0)+(ty*width+tx)*(mode==4?1:2);
    if(mode==4){uint index_value=vram(offset);if(index_value==0u)return false;color=palette(int(index_value));}
    else color=vhalf(offset);
    return true;
}
uint blend(uint a,uint b,int eva,int evb) {
    eva=min(eva,16);evb=min(evb,16);
    int r=min(31,(int(a&31u)*eva+int(b&31u)*evb+8)/16);
    int ag=int(((a>>4u)&62u)|(a>>15u)),bg=int(((b>>4u)&62u)|(b>>15u));
    int g=min(63,(ag*eva+bg*evb+8)/16);
    int blue=min(31,(int((a>>10u)&31u)*eva+int((b>>10u)&31u)*evb+8)/16);
    return uint(r|((g/2)<<5)|(blue<<10));
}
uint brightness(uint c,int value,bool light) {
    value=min(value,16);
    ivec3 v=ivec3(int(c&31u),int(((c>>4u)&62u)|(c>>15u)),int((c>>10u)&31u));
    if(light)v+=((ivec3(31,63,31)-v)*value+ivec3(8))/16;
    else v-=(v*value+ivec3(7))/16;
    return uint(v.x|((v.y/2)<<5)|(v.z<<10));
}
void output_color(uint color) {
    ivec3 c=ivec3(int(color&31u),int((color>>5u)&31u),int((color>>10u)&31u));
    ivec3 rgb=(c<<3)|(c>>2);
    if(graded!=0){int index=(rgb.x>>3)|((rgb.y>>3)<<5)|((rgb.z>>3)<<10);result=vec4(texelFetch(grading,ivec2(index&255,index>>8),0).rgb,1.0);}
    else result=vec4(vec3(rgb)/255.0,1.0);
}
int stencil_at(int x) {
    if(x<0 || x>=240 || native_y<0 || native_y>=160)return 0;
    return int(floor(texelFetch(window_plane,ivec2(x,row_id),0).g*255.0+0.5));
}
int raw_window(int x,int y,int object_x,int dispcnt) {
    if((dispcnt&57344)==0)return 63;
    if((dispcnt&8192)!=0 && in_window(y,half_at(68),160) && in_window(x,half_at(64),240))return half_at(72)&63;
    if((dispcnt&16384)!=0 && in_window(y,half_at(70),160) && in_window(x,half_at(66),240))return (half_at(72)>>8)&63;
    if(y!=native_y && (dispcnt&32768)!=0)return 0;
    return (half_at(74)>>(y==native_y && (dispcnt&32768)!=0 && stencil_at(object_x)!=0?8:0))&63;
}
void main() {
    row_id=int(gl_FragCoord.y)/(window_pass!=0?1:scale);
    ivec4 config=meta(128);native_y=config.x;native_left=config.y;row_flags=config.z;
    physical_x=int(gl_FragCoord.x)/(window_pass!=0?1:scale);
    sub_x=int(gl_FragCoord.x)%scale;sub_y=int(gl_FragCoord.y)%scale;
    int dispcnt=half_at(0),hx=physical_x-native_left;
    if(window_pass!=0) {
        bool stencil=false;
        if((dispcnt&32768)!=0 && native_y>=0 && native_y<160)for(int index=0;index<128;++index) {
            uint color;int mode,key;
            if(object_pixel(index,physical_x,native_y,dispcnt,true,color,mode,key)==2 && mode==2){stencil=true;break;}
        }
        int control=63;
        if((dispcnt&57344)!=0) {
            if((dispcnt&8192)!=0 && in_window(native_y,half_at(68),160) && in_window(physical_x,half_at(64),240))control=half_at(72)&63;
            else if((dispcnt&16384)!=0 && in_window(native_y,half_at(70),160) && in_window(physical_x,half_at(66),240))control=(half_at(72)>>8)&63;
            else control=(half_at(74)>>(stencil?8:0))&63;
        }
        result=vec4(float(control)/255.0,stencil?1.0:0.0,0.0,1.0);return;
    }
    if((row_flags&16)!=0){output_color(0u);return;}
    if((dispcnt&128)!=0){output_color(32767u);return;}
    bool horizontal_margin=hx<0 || hx>=240,margin=horizontal_margin || native_y<0 || native_y>=160;
    bool window_controls_uniform=true;int uniform_control=int(floor(texelFetch(window_plane,ivec2(0,row_id),0).r*255.0+0.5));
    if((row_flags&1)==0 && (row_flags&2)!=0 && (dispcnt&57344)!=0 && horizontal_margin)
        for(int x=1;x<240;++x)if(int(floor(texelFetch(window_plane,ivec2(x,row_id),0).r*255.0+0.5))!=uniform_control){window_controls_uniform=false;break;}
    bool black_nonuniform=(row_flags&1)==0 && (row_flags&2)!=0 && (row_flags&4)==0 && !window_controls_uniform;
    if((black_nonuniform && horizontal_margin) || ((dispcnt&3840)!=0 &&
        (((row_flags&32)!=0 && horizontal_margin) || ((row_flags&64)!=0 && hx<0) || ((row_flags&128)!=0 && hx>=240)))){output_color(0u);return;}
    ivec4 w=policy(4,physical_x);
    int shift=config.w!=0 ? meta(134).x : 0;
    int control=raw_window(w.x-shift,native_y,w.y-shift,dispcnt);
    if((row_flags&1)==0 && (row_flags&2)!=0 && (row_flags&4)==0 && horizontal_margin)control=window_controls_uniform?uniform_control:0;
    int bldcnt=half_at(80),alpha=half_at(82),effect=(bldcnt>>6)&3;
    Pixel top=Pixel(palette(0),1879048192,5,(control&32)!=0 && (bldcnt&32)!=0,(bldcnt&8192)!=0,true,false),second=empty_pixel();
    ivec4 authored=policy(6,physical_x);
    bool foreign=(row_flags&256)!=0;
    if(foreign)top=Pixel(uint(authored.z),65536,2,(control&32)!=0 && (bldcnt&4)!=0,(bldcnt&1024)!=0,true,false);
    bool foreign_hud=false;
    for(int layer=0;layer<4;++layer) {
        ivec4 background_sample=policy(layer,physical_x);int flags=background_sample.z;
        if((flags&1)!=0 || (foreign && (flags&32)==0))continue;
        if((control&(1<<layer))==0 && (flags&16)==0 && ((flags&4)==0 || (row_flags&1)!=0))continue;
        if((row_flags&1)==0 && (flags&2)!=0 && ((flags&4)!=0 || margin) && background_sample.x>=0 && background_sample.x<240 &&
            (raw_window(background_sample.x,background_sample.y,background_sample.x,dispcnt)&(1<<layer))==0)continue;
        uint color;int key;
        if(background(layer,hx,native_y,dispcnt,color,key)) {
            int blend_control=((flags&4)!=0 && (row_flags&1)==0)?raw_window(background_sample.x,background_sample.y,background_sample.x,dispcnt):control;
            Pixel candidate=Pixel(color,key,layer,(blend_control&32)!=0 && (bldcnt&(1<<layer))!=0,(bldcnt&(256<<layer))!=0,true,false);
            if(foreign && !foreign_hud){top=candidate;second=empty_pixel();foreign_hud=true;}
            else insert_pixel(top,second,candidate);
        }
    }
    if(!foreign && authored.y!=0 && (control&4)!=0) {
        Pixel old=top;top=Pixel(blend(uint(authored.x),old.color,authored.y,16-authored.y),65536,2,
            (control&32)!=0 && (bldcnt&4)!=0,(bldcnt&1024)!=0,true,false);second=old;
    }
    // One OBJ-layer pixel in OAM order (blend::cover_object in gba_blend.h).
    Pixel object=empty_pixel();
    ivec4 world=meta(133);
    bool world_clip=(row_flags&512)!=0 && margin && (hx-shift<world.z || hx-shift>=world.w);
    if((dispcnt&4096)!=0)for(int index=0;index<128;++index) {
        ivec4 placement=meta(index);bool bypass=(row_flags&1)==0 && (row_flags&4)!=0 && margin && (placement.w&4)!=0;
        if((control&16)==0 && !bypass)continue;
        if(world_clip && (placement.w&32768)==0)continue;
        uint color;int mode,key;
        int hit=object_pixel(index,hx-shift,native_y,dispcnt,false,color,mode,key);
        if(hit==0 || (object.valid && key/256>=object.key/256))continue;
        // An opaque OBJ-window dot only sets the native stencil.
        if(mode==2 && (hit==2 || margin))continue;
        if(hit==2)object=Pixel(color,key,4,(control&32)!=0 && (bldcnt&16)!=0,(bldcnt&4096)!=0,true,mode==1);
        else if(object.valid)object.key=(key/256)*256+(object.key&255);
    }
    insert_pixel(top,second,object);
    ivec4 authored_primitive=policy(5,physical_x);
    if((authored_primitive.z&1)!=0 && ((authored_primitive.z&8)!=0 || (control&16)!=0))
        insert_pixel(top,second,Pixel(uint(authored_primitive.x),authored_primitive.y,4,
            (authored_primitive.z&2)!=0 && (control&32)!=0,(authored_primitive.z&4)!=0,true,(authored_primitive.z&16)!=0));
    if(w.w!=0)insert_pixel(top,second,Pixel(uint(authored_primitive.w),-1,0,false,false,true,false));
    uint color=top.color;
    bool partner=second.valid && second.t2;
    if((top.semi && partner) || (top.t1 && effect==1 && partner))color=blend(color,second.color,alpha&31,(alpha>>8)&31);
    else if(top.t1 && effect==2)color=brightness(color,half_at(84)&31,true);
    else if(top.t1 && effect==3)color=brightness(color,half_at(84)&31,false);
    output_color(color);
}
)GLSL";
