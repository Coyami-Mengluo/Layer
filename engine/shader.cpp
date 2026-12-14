#include "pipeline.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>

namespace layer::gfx {
namespace {
using Str=std::string;
View strip(View v){
    auto a=v.find_first_not_of(" \t\r");
    if(a==View::npos)return {};
    return v.substr(a,v.find_last_not_of(" \t\r")-a+1);
}
View take(View& v,char sep){
    size_t end=v.find(sep);
    auto before=v.substr(0,end);
    v=end==View::npos?View():strip(v.substr(end+1));
    return strip(before);
}
unsigned number(View s,unsigned limit){
    ensure(!s.empty(),"missing shader index");
    unsigned n=0;
    auto [end,ec]=std::from_chars(s.data(),s.data()+s.size(),n);
    ensure(ec==std::errc{} && end==s.data()+s.size() && n<limit,"shader index");
    return n;
}
struct Reference {
    View file;
    unsigned slot,last;
    Str mask;
};
Reference parse(View v,bool declaration=false){
    ensure(v.find('[')!=View::npos && v.find(']')!=View::npos,"malformed register");
    View file=take(v,'[');
    auto idx=take(v,']');
    if(file=="CONST" && v.starts_with("[") && idx=="0"){
        v.remove_prefix(1);
        ensure(v.find(']')!=View::npos,"malformed uniform");
        idx=take(v,']');
    }
    auto sep=idx.find("..");
    auto first=number(idx.substr(0,sep),192);
    auto last=sep==View::npos?first:number(idx.substr(sep+2),192);
    ensure(first<=last && (declaration || first==last),"shader range");
    if(!v.empty()){
        ensure(v.front()=='.' && v.size()>=2 && v.size()<=5,"writemask");
        v.remove_prefix(1);
        ensure(v.find_first_not_of("xyzw")==View::npos,"swizzle");
    }
    return {file,first,last,Str(v)};
}
Str rgba(unsigned slot){return std::to_string(slot);}
Str convert(View s,bool integral){
    u32 bits=0;
    if(s.starts_with("0x")){
        auto [end,ec]=std::from_chars(s.data()+2,s.data()+s.size(),bits,16);
        ensure(ec==std::errc{} && end==s.data()+s.size() && integral==false,"float literal");
    }else{
        ensure(!s.empty() && s.size()<64,"invalid float");
        Str value(s);
        char* end=nullptr;
        if(integral)bits=u32(std::strtoll(value.c_str(),&end,0));
        else{
            float v=std::strtof(value.c_str(),&end);
            ensure(std::isfinite(v),"non-finite literal");
            bits=std::bit_cast<u32>(v);
        }
        ensure(end==value.c_str()+value.size(),"malformed literal");
    }
    return std::to_string(bits)+"u";
}

struct TextProgram {
    bool frag;
    Shader result;
    Str declarations,locals,code,tail;
    std::array<std::array<bool,192>,4> declared{};
    bool position=false,paint=false;
    unsigned count=0;
    enum class Block {If,Else,Loop};
    std::vector<Block> flow;
    bool address=false,looping=false;
    unsigned loops=0,loopStart=0;

    explicit TextProgram(bool fragment):frag(fragment){}
    Str uniforms()const{return frag?"fc":"vc";}
    Str reg(View file,unsigned slot,bool write=false){
        unsigned kind;
        Str prefix;
        if(file=="IN"){kind=0;prefix="a";}
        else if(file=="OUT"){kind=1;prefix="o";}
        else if(file=="TEMP"){kind=2;prefix="t";}
        else if(file=="IMM"){kind=3;prefix="k";}
        else if(file=="CONST" && !write){
            result.constants=std::max(result.constants,slot+1);
            return uniforms()+"["+rgba(slot)+"]";
        }else throw Error("unsupported register file");
        ensure(declared[kind][slot] && (!write || kind==1 || kind==2),"undeclared shader register");
        return prefix+rgba(slot);
    }
    Str source(View text){
        bool minus=text.starts_with("-");
        if(minus)text.remove_prefix(1);
        bool absolute=text.size()>=2 && text.front()=='|' && text.back()=='|';
        if(absolute)text=text.substr(1,text.size()-2);
        // Mesa uses address register zero for gradient stops. Both the
        // register and the final uniform index stay bounded for all inputs.
        bool dynamic=text.starts_with("CONST[ADDR[0].x");
        if(dynamic){
            ensure(address && result.constants,"undeclared uniform address");
            text.remove_prefix(View("CONST[ADDR[0].x").size());
            ensure(!text.empty() && text.front()=='+',"constant address offset");
            text.remove_prefix(1);
        }
        Str indexed;
        if(dynamic)indexed="CONST["+Str(text);
        auto ref=parse(dynamic?View(indexed):text);
        Str value;
        if(dynamic){
            ensure(ref.slot<result.constants,"constant offset");
            value=uniforms()+"[clamp(addr+"+rgba(ref.slot)+",0,"+rgba(result.constants-1)+")]";
        }else value=reg(ref.file,ref.slot);
        if(ref.mask.size()==1)ref.mask.resize(4,ref.mask[0]);
        ensure(ref.mask.empty() || ref.mask.size()==4,"shader swizzle width");
        if(!ref.mask.empty())value+="."+ref.mask;
        if(absolute)value="abs("+value+")";
        if(minus)value="(-"+value+")";
        return value;
    }
    Str varying(View semantic){
        if(semantic=="COLOR")return "color0";
        auto r=parse(semantic);
        ensure(r.slot<16 && r.mask.empty(),"varying index");
        if(r.file=="GENERIC")return "vary"+rgba(r.slot);
        if(r.file=="TEXCOORD")return "tex"+rgba(r.slot);
        if(r.file=="COLOR")return "color"+rgba(r.slot);
        throw Error("unsupported varying");
    }
    void declare(View line){
        auto ref=parse(take(line,','),true);
        auto semantic=take(line,',');
        if(ref.file=="ADDR"){
            ensure(!address && !ref.last,"address register");
            address=true;
            locals+="int addr=0;\n";
            return;
        }
        if(ref.file=="CONST"){
            result.constants=std::max(result.constants,ref.last+1);
            return;
        }
        if(ref.file=="SAMP" || ref.file=="SVIEW"){
            ensure(frag && ref.last<16 && (ref.file=="SAMP" || semantic=="2D"),"sampler type");
            return;
        }
        if(ref.file=="TEMP"){
            for(unsigned k=ref.slot;k<=ref.last;++k){
                ensure(!declared[2][k],"duplicate temporary");
                declared[2][k]=true;
                locals+="vec4 t"+rgba(k)+"=vec4(0.0);\n";
            }
            return;
        }
        bool input=ref.file=="IN";
        ensure((input || ref.file=="OUT") && ref.last<16,"shader declaration");
        for(unsigned k=ref.slot;k<=ref.last;++k){
            auto& seen=declared[input?0:1][k];
            ensure(!seen,"duplicate shader declaration");
            seen=true;
            auto index=rgba(k);
            if(input){
                if(!frag){
                    declarations+="layout(location="+index+") in vec4 a"+index+";\n";
                    result.attributes|=1u<<k;
                }else if(semantic=="POSITION" || semantic=="POSITION[0]")
                    locals+="vec4 a"+index+"=gl_FragCoord;\n";
                else{
                    auto symbol=varying(semantic);
                    declarations+="in vec4 "+symbol+";\n";
                    locals+="vec4 a"+index+"="+symbol+";\n";
                }
            }else{
                auto id="o"+index;
                locals+="vec4 "+id+"=vec4(0.0,0.0,0.0,1.0);\n";
                if(frag){
                    ensure(!paint && (semantic=="COLOR" || semantic=="COLOR[0]" || semantic.empty()),"fragment output");
                    paint=true;
                    tail+="fragColor="+id+";\n";
                }else if(semantic=="PSIZE" || semantic=="PSIZE[0]"){
                    tail+="gl_PointSize=clamp("+id+".x,1.0,64.0);\n";
                }else if(semantic=="POSITION" || semantic=="POSITION[0]"){
                    ensure(!position,"position already set");
                    position=true;
                    tail+="gl_Position=vec4("+id+".xy*layerView.xy,dot("+id+".zw,layerView.zw),"+id+".w);\n";
                }else{
                    auto symbol=varying(semantic);
                    declarations+="out vec4 "+symbol+";\n";
                    tail+=symbol+"="+id+";\n";
                }
            }
        }
    }

    void immediate(View line){
        auto name=parse(take(line,' '));
        auto type=take(line,'{');
        ensure(name.file=="IMM" && !declared[3][name.slot] && line.ends_with("}") &&
               (type=="FLT32" || type=="UINT32" || type=="INT32"),"immediate declaration");
        line=strip(line.substr(0,line.size()-1));
        declared[3][name.slot]=true;
        locals+="vec4 k"+rgba(name.slot)+"=uintBitsToFloat(uvec4(";
        for(int i=0;i<4;++i){
            if(i)locals+=",";
            locals+=convert(take(line,','),type!="FLT32");
        }
        ensure(line.empty(),"extra literal data");
        locals+="));\n";
    }

    Str operation(View opcode,View args){
        auto a=source(take(args,','));
        if(opcode=="MOV")return a;
        if(opcode=="ABS")return "abs("+a+")";
        if(opcode=="FLR")return "floor("+a+")";
        if(opcode=="FRC")return "fract("+a+")";
        if(opcode=="CEIL")return "ceil("+a+")";
        if(opcode=="ROUND")return "roundEven("+a+")";
        if(opcode=="TRUNC")return "trunc("+a+")";
        if(opcode=="SSG")return "sign("+a+")";
        if(opcode=="RCP")return "vec4(1.0/"+a+".x)";
        if(opcode=="RSQ")return "vec4(inversesqrt(abs("+a+".x)))";
        if(opcode=="SQRT")return "vec4(sqrt("+a+".x))";
        if(opcode=="EX2")return "vec4(exp2("+a+".x))";
        if(opcode=="LG2")return "vec4(log2("+a+".x))";
        if(opcode=="COS")return "vec4(cos("+a+".x))";
        if(opcode=="SIN")return "vec4(sin("+a+".x))";
        if(opcode=="DDX" && frag)return "dFdx("+a+")";
        if(opcode=="DDY" && frag)return "dFdy("+a+")";
        if(opcode=="TEX" || opcode=="TXB" || opcode=="TXL" || opcode=="TXP"){
            auto sampler=parse(take(args,','));
            ensure(frag && sampler.file=="SAMP" && sampler.slot<16 && take(args,',')=="2D","texture instruction");
            result.samplers|=1u<<sampler.slot;
            auto unit="s"+rgba(sampler.slot);
            if(opcode=="TXL")return "textureLod("+unit+","+a+".xy,"+a+".w)";
            if(opcode=="TXP")return "textureProj("+unit+","+a+")";
            return "texture("+unit+","+a+".xy"+(opcode=="TXB"?","+a+".w":"")+")";
        }
        auto b=source(take(args,','));
        // The advertised GLSL 1.20 profile has no native integers. Mesa
        // represents these shifts with numeric floating-point operands.
        if(opcode=="SHL")return "trunc("+a+")*exp2(clamp(trunc("+b+"),0.0,31.0))";
        if(opcode=="ISHR" || opcode=="USHR")
            return "floor("+a+"*exp2(-clamp(trunc("+b+"),0.0,31.0)))";
        if(opcode=="MUL")return a+"*"+b;
        if(opcode=="ADD")return a+"+"+b;
        if(opcode=="SUB")return a+"-"+b;
        if(opcode=="DIV")return a+"/"+b;
        if(opcode=="MIN")return "min("+a+","+b+")";
        if(opcode=="MAX")return "max("+a+","+b+")";
        if(opcode=="DP2")return "vec4(dot("+a+".xy,"+b+".xy))";
        if(opcode=="DP3")return "vec4(dot("+a+".xyz,"+b+".xyz))";
        if(opcode=="DP4")return "vec4(dot("+a+","+b+"))";
        if(opcode=="POW")return "vec4(pow("+a+".x,"+b+".x))";
        if(opcode=="SLT")return "vec4(lessThan("+a+","+b+"))";
        if(opcode=="SGE")return "vec4(greaterThanEqual("+a+","+b+"))";
        if(opcode=="SNE")return "vec4(notEqual("+a+","+b+"))";
        if(opcode=="SEQ")return "vec4(equal("+a+","+b+"))";
        if(opcode!="MAD" && opcode!="FMA" && opcode!="LRP" && opcode!="CMP" && opcode!="UCMP")
            throw Error("unsupported shader operation "+Str(opcode.substr(0,16)));
        auto c=source(take(args,','));
        if(opcode=="LRP")return "mix("+c+","+b+","+a+")";
        if(opcode=="CMP")return "mix("+c+","+b+",lessThan("+a+",vec4(0)))";
        if(opcode=="UCMP")return "mix("+c+","+b+",notEqual(floatBitsToUint("+a+"),uvec4(0)))";
        return a+"*"+b+"+"+c;
    }
    void instruction(View op,View line){
        ensure(++result.instructions<=256,"shader instruction limit");
        if(op=="IF" || op=="UIF"){
            ensure(flow.size()<16,"shader nesting limit");
            auto cond=source(take(line,':'));
            code+=op=="UIF"?"if(floatBitsToUint("+cond+".x)!=0u){\n":
                           "if("+cond+".x!=0.0){\n";
            flow.push_back(Block::If);
            return;
        }
        if(op=="ELSE" || op=="ENDIF"){
            ensure(!flow.empty() && flow.back()!=Block::Loop,"unmatched shader branch");
            if(op=="ELSE"){
                ensure(flow.back()==Block::If,"duplicate ELSE");
                flow.back()=Block::Else;
                code+="}else{\n";
            }else{
                flow.pop_back();code+="}\n";
            }
            return;
        }
        if(op=="BGNLOOP"){
            ensure(!looping && ++loops<=2 && flow.size()<16,"loop limit");
            flow.push_back(Block::Loop);
            looping=true;
            loopStart=result.instructions;
            code+="for(int iter=0;iter<32;++iter){\n";
            return;
        }
        if(op=="ENDLOOP"){
            ensure(!flow.empty() && flow.back()==Block::Loop &&
                   result.instructions-loopStart<=32,"invalid shader loop");
            flow.pop_back();looping=false;
            code+="}\n";
            return;
        }
        if(op=="BRK"){
            ensure(looping,"unexpected break");
            code+="break;\n";
            return;
        }
        if(op=="ARL"){
            ensure(address && take(line,',')=="ADDR[0].x","address write");
            code+="addr=int(clamp(floor("+source(line)+".x),-192.0,192.0));\n";
            return;
        }
        if(op=="KILL" && frag){code+="discard;\n";return;}
        if(op=="KILL_IF" && frag){
            code+="if(any(lessThan("+source(line)+",vec4(0))))discard;\n";return;
        }
        bool sat=op.ends_with("_SAT");
        if(sat)op.remove_suffix(4);
        auto d=parse(take(line,','));
        auto target=reg(d.file,d.slot,true);
        auto value=operation(op,line);
        if(sat)value="clamp("+value+",0.0,1.0)";
        auto mask=d.mask.empty()?"":"."+d.mask;
        for(size_t i=0;i<d.mask.size();++i)
            ensure(d.mask.find(d.mask[i])==i,"duplicate destination component");
        code+=target+mask+"=("+value+")"+mask+";\n";
    }

    Shader run(View text){
        ensure(!text.empty() && text.size()<=32768,"shader length");
        text=strip(text.substr(0,text.find('\0')));
        ensure(take(text,'\n')==(frag?"FRAG":"VERT"),"expected TGSI vertex or fragment text");
        bool end=false;
        while(!text.empty()){
            ensure(++count<768,"too many shader statements");
            auto line=take(text,'\n');
            if(line.empty())continue;
            if(auto colon=line.find(':');colon!=View::npos){
                number(strip(line.substr(0,colon)),65536);
                line=strip(line.substr(colon+1));
            }
            if(line.starts_with("IMM[")){immediate(line);continue;}
            auto op=take(line,' ');
            if(op=="END"){end=true;break;}
            if(op=="DCL"){declare(line);continue;}
            if(op=="PROPERTY"){
                auto flag=take(line,' ');
                ensure(flag=="FS_COLOR0_WRITES_ALL_CBUFS" || flag=="FS_COORD_ORIGIN" ||
                       flag=="FS_COORD_PIXEL_CENTER" || flag=="NEXT_SHADER","shader property");
                continue;
            }
            instruction(op,line);
        }
        ensure(end && flow.empty() && (frag?paint:position),"incomplete shader");
        Str header="#version 300 es\nprecision highp float;\nprecision highp int;\n";
        if(frag)header+="out vec4 fragColor;\n";
        else header+="uniform vec4 layerView;\n";
        if(result.constants)
            header+="uniform vec4 "+uniforms()+"["+rgba(result.constants)+"];\n";
        for(unsigned i=0;i<16;++i)if(result.samplers&(1u<<i))
            header+="uniform sampler2D s"+rgba(i)+";\n";
        result.glsl=header+declarations+"void main(){\n"+locals+code+tail+"}\n";
        ensure(result.glsl.size()<=65536,"generated shader length");
        return std::move(result);
    }
};
} // namespace

Shader translateShader(View text,bool fragment){return TextProgram(fragment).run(text);}
} // namespace layer::gfx
