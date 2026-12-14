#include "media.h"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace layer {
namespace {
u64 octal(const u8* p,unsigned bytes){
    u64 value=0;
    unsigned i=0;
    while(i<bytes && p[i]==' ')++i;
    unsigned start=i;
    while(i<bytes && p[i]>='0' && p[i]<='7')
        value=value*8+(p[i++]-'0');
    if(i==start)throw Error("TAR 长度无效");
    for(;i<bytes;i++)
        if(p[i] && p[i]!=' ')throw Error("不支持此 TAR 数字格式");
    return value;
}

bool emptyBlock(const Bytes& header){
    return std::all_of(header.begin(),header.end(),[](u8 value){return value==0;});
}
} // namespace

// Read the standard-system x86_64_virt distribution in place. Only eight
// exact, ordinary members are mapped. No archive pathname is passed to the
// filesystem and no launcher, program or config from the bundle is executed.
bool openHarmonyTar(Image& image,Boot& boot){
    using View=std::string_view;
    constexpr View root="openharmony-qemu-x86_64-x86_64_virt";
    const auto first=image.read(0,100);
    View top(reinterpret_cast<const char*>(first.data()),100);
    top=top.substr(0,top.find('\0'));
    if (!top.starts_with(root))return false;
    top=top.substr(0,top.find('/'));
    View suffix=top.substr(root.size());
    if (!suffix.empty() && suffix!="-phone" && suffix!="-2in1")return false;
    constexpr View files[]={"updater.img","system.img","vendor.img","sys_prod.img","chip_prod.img",
                             "userdata.img","bzImage","ramdisk.img"};
    std::array<Region,8> parts{};
    if(image.size()%512 || image.size()>(16ULL<<30))throw Error("OpenHarmony 包大小无效");
    u64 next=0;
    bool end=false,extended=false;
    for(unsigned index=0;index<32768 && next<=image.size()-512;++index) {
        auto h=image.read(next,512);
        next+=512;
        if(emptyBlock(h)){
            end=next<=image.size()-512 && emptyBlock(image.read(next,512));
            break;
        }
        unsigned sum=0;
        for(unsigned i=0;i<512;++i)
            sum+=(i>=148 && i<156)?32:h[i];
        if(sum!=octal(h.data()+148,8) || std::memcmp(h.data()+257,"ustar",5))
            throw Error("OpenHarmony TAR 头校验失败");
        const u64 length=octal(h.data()+124,12);
        if(length>image.size()-next)throw Error("OpenHarmony 分区不完整");
        u64 at=next;
        next+=(length+511)&~511ULL;
        View name(reinterpret_cast<const char*>(h.data()),100);
        name=name.substr(0,name.find('\0'));
        bool special=extended;
        extended=h[156]=='L'||h[156]=='K'||h[156]=='x';
        if(!name.starts_with(top))continue;
        name.remove_prefix(top.size());
        if(!name.starts_with("/images/"))continue;
        name.remove_prefix(8);
        for(unsigned k=0;k<parts.size();++k){
            if(files[k]!=name)continue;
            if(special || (h[156] && h[156]!='0') || (h[262]==0 && h[345]) || parts[k].bytes ||
               length<512 || length>UINT32_MAX)
                throw Error("OpenHarmony 分区类型、数量或长度无效");
            parts[k]=Region(at,u32(length));
        }
    }
    if(!end)throw Error("OpenHarmony 归档不完整或条目过多");
    for(const auto& r:parts)if(!r.bytes)throw Error("缺少 OpenHarmony 内核、初始内存盘或系统分区");
    if(parts[7].bytes>256*1024*1024 || le16(image.read(parts[7].start,2).data())!=0x8b1f)
        throw Error("OpenHarmony 初始内存盘格式无效");
    for(unsigned i=1;i<=5;++i){
        const auto& part=parts[i];
        if (part.bytes<4096 || part.bytes%512)throw Error("OpenHarmony 分区长度无效");
        auto magic=image.read(part.start+1024,60);
        if (i==5 ? le32(magic.data())!=0xf2f52010 : le16(magic.data()+56)!=0xef53)
            throw Error("OpenHarmony 分区文件系统不匹配");
    }
    std::copy_n(parts.begin(),6,boot.volumes.begin());
    boot.linuxImage=parts[6];boot.initrd=parts[7];
    boot.openHarmony=true;
    return true;
}
} // namespace layer
