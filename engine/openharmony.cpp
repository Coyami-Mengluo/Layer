#include "media.h"
#include <algorithm>
#include <cctype>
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

// Parse an ANDROID! boot image embedded inside a Huawei UPDATE.APP partition.
// Supports v0-v4 headers while bounding all offsets strictly inside [dataStart, dataStart + dataLen].
bool parseAndroidSubimage(Image& image,u64 dataStart,u64 dataLen,Region& outKernel,Region& outRamdisk){
    if(dataLen<2048)return false;
    auto h=image.read(dataStart,2048);
    if(std::memcmp(h.data(),"ANDROID!",8)!=0)return false;
    const u8* p=h.data();
    const u32 version=le32(p+40);
    if(version>4)return false;
    const bool modern=version>=3;
    const u32 page=modern?4096u:le32(p+36);
    if(page<2048 || page>65536 || (page&(page-1)))return false;
    const u32 kernelSize=le32(p+8);
    const u32 ramdiskSize=le32(p+(modern?12:16));
    if(kernelSize>128u<<20 || ramdiskSize>256u<<20)return false;
    auto alignUp=[page](u64 n){return (n+page-1)&~(u64(page)-1);};
    const u64 kEnd=u64(page)+alignUp(kernelSize);
    const u64 rEnd=kEnd+alignUp(ramdiskSize);
    if(kEnd>dataLen)return false;
    if(kernelSize && !outKernel.bytes)
        outKernel=Region(dataStart+page,kernelSize);
    if(ramdiskSize && rEnd<=dataLen && !outRamdisk.bytes)
        outRamdisk=Region(dataStart+kEnd,ramdiskSize);
    return outKernel.bytes || outRamdisk.bytes;
}

std::string upperAscii(std::string_view sv){
    std::string out;
    out.reserve(sv.size());
    for(char c:sv){
        if(c=='\0')break;
        if(c>='a' && c<='z')out.push_back(char(c-'a'+'A'));
        else if(c>=32 && c<127)out.push_back(c);
    }
    while(!out.empty() && out.back()==' ')out.pop_back();
    return out;
}

std::string_view stripTarPrefix(std::string_view name){
    while(name.starts_with("./"))name.remove_prefix(2);
    while(!name.empty() && name.front()=='/')name.remove_prefix(1);
    auto slash=name.rfind('/');
    return slash==std::string_view::npos?name:name.substr(slash+1);
}
} // namespace

// Read the standard-system x86_64_virt distribution OR an ARM64 HarmonyOS /
// DevEco Studio emulator TAR bundle in place. Only known kernel, ramdisk and
// partition image members are mapped; no archive path is passed to the host OS.
bool openHarmonyTar(Image& image,Boot& boot){
    using View=std::string_view;
    if(image.size()<1024 || image.size()%512 || image.size()>(32ULL<<30))return false;
    const auto first=image.read(0,512);
    if(std::memcmp(first.data()+257,"ustar",5)!=0)return false;

    View top(reinterpret_cast<const char*>(first.data()),100);
    top=top.substr(0,top.find('\0'));
    constexpr View x64Root="openharmony-qemu-x86_64-x86_64_virt";
    const bool strictX64=top.starts_with(x64Root);
    if(strictX64){
        top=top.substr(0,top.find('/'));
        View suffix=top.substr(x64Root.size());
        if(!suffix.empty() && suffix!="-phone" && suffix!="-2in1")return false;
        constexpr View files[]={"updater.img","system.img","vendor.img","sys_prod.img","chip_prod.img",
                                 "userdata.img","bzImage","ramdisk.img"};
        std::array<Region,8> parts{};
        if(image.size()>(16ULL<<30))throw Error("OpenHarmony 包大小无效");
        u64 next=0;
        bool end=false,extended=false;
        for(unsigned index=0;index<32768 && next<=image.size()-512;++index){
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
            if(part.bytes<4096 || part.bytes%512)throw Error("OpenHarmony 分区长度无效");
            auto magic=image.read(part.start+1024,60);
            if(i==5 ? le32(magic.data())!=0xf2f52010 : le16(magic.data()+56)!=0xef53)
                throw Error("OpenHarmony 分区文件系统不匹配");
        }
        std::copy_n(parts.begin(),6,boot.volumes.begin());
        boot.linuxImage=parts[6];boot.initrd=parts[7];
        boot.openHarmony=true;
        return true;
    }

    // ARM64 HarmonyOS / OpenHarmony / DevEco Studio emulator TAR bundle.
    std::array<Region,6> vols{};
    Region kernel{},ramdisk{};
    u64 next=0;
    bool end=false,extended=false;
    for(unsigned index=0;index<32768 && next<=image.size()-512;++index){
        auto h=image.read(next,512);
        next+=512;
        if(emptyBlock(h)){
            end=true;
            break;
        }
        unsigned sum=0;
        for(unsigned i=0;i<512;++i)
            sum+=(i>=148 && i<156)?32:h[i];
        if(sum!=octal(h.data()+148,8) || std::memcmp(h.data()+257,"ustar",5))
            return false;
        const u64 length=octal(h.data()+124,12);
        if(length>image.size()-next)return false;
        u64 at=next;
        next+=(length+511)&~511ULL;
        bool special=extended;
        extended=h[156]=='L'||h[156]=='K'||h[156]=='x';
        if(special || (h[156] && h[156]!='0') || length<512 || length>UINT32_MAX)continue;
        View rawName(reinterpret_cast<const char*>(h.data()),100);
        rawName=rawName.substr(0,rawName.find('\0'));
        View base=stripTarPrefix(rawName);
        if((base=="Image" || base=="Image.gz" || base=="kernel" ||
            base=="kernel-ranchu" || base=="kernel-ranchu-64") && !kernel.bytes){
            kernel=Region(at,u32(length));
        } else if((base=="ramdisk.img" || base=="ramdisk-qemu.img" || base=="initrd.img") && !ramdisk.bytes){
            ramdisk=Region(at,u32(length));
        } else if(base=="updater.img" && !vols[0].bytes){
            vols[0]=Region(at,u32(length));
        } else if((base=="system.img" || base=="super.img") && !vols[1].bytes){
            vols[1]=Region(at,u32(length));
        } else if(base=="vendor.img" && !vols[2].bytes){
            vols[2]=Region(at,u32(length));
        } else if((base=="sys_prod.img" || base=="product.img") && !vols[3].bytes){
            vols[3]=Region(at,u32(length));
        } else if((base=="chip_prod.img" || base=="odm.img") && !vols[4].bytes){
            vols[4]=Region(at,u32(length));
        } else if(base=="userdata.img" && !vols[5].bytes){
            vols[5]=Region(at,u32(length));
        }
    }
    if(!end || !kernel.bytes)return false;
    bool hasVolume=std::any_of(vols.begin(),vols.end(),[](const Region& r){return r.bytes!=0;});
    if(!ramdisk.bytes && !hasVolume)return false;
    if(ramdisk.bytes>256*1024*1024)throw Error("HarmonyOS 初始内存盘过大");
    boot.volumes=vols;
    boot.linuxImage=kernel;
    boot.initrd=ramdisk;
    boot.openHarmony=true;
    return true;
}

// Native Huawei UPDATE.APP parser (HarmonyOS 2/3/4 & EMUI firmware packages).
// Walks 4-byte aligned module headers with magic 55 AA 5A A5 (0xA55AAA55 LE),
// extracting ARM64 KERNEL/BOOT, RAMDISK, and partition volumes in place.
bool huaweiUpdateApp(Image& image,Boot& boot){
    if(image.size()<128)return false;
    const size_t probeLen=size_t(std::min<u64>(image.size(),512));
    auto probe=image.read(0,probeLen);
    u64 pos=UINT64_MAX;
    for(size_t off=0;off+92<=probeLen;off+=4){
        if(le32(probe.data()+off)==0xa55aaa55u){
            u32 hlen=le32(probe.data()+off+4);
            if(hlen>=92 && hlen<=4096 && off+hlen<=image.size()){
                pos=off;
                break;
            }
        }
    }
    if(pos==UINT64_MAX)return false;

    Region kernel{},ramdisk{};
    std::array<Region,6> vols{};
    unsigned modules=0;
    while(modules<256 && pos+92<=image.size()){
        auto h=image.read(pos,92);
        if(le32(h.data())!=0xa55aaa55u)break;
        const u32 headerLen=le32(h.data()+4);
        const u32 dataLen=le32(h.data()+24);
        if(headerLen<92 || headerLen>65536 || headerLen>image.size()-pos)break;
        const u64 dataStart=pos+headerLen;
        if(dataLen>image.size()-dataStart)break;
        ++modules;

        const std::string name=upperAscii(std::string_view(reinterpret_cast<const char*>(h.data()+60),16));
        if(dataLen>=64){
            if(name=="KERNEL" || name=="BOOT" || name=="BOOT_A"){
                auto head=image.read(dataStart,64);
                if(std::memcmp(head.data(),"ANDROID!",8)==0){
                    parseAndroidSubimage(image,dataStart,dataLen,kernel,ramdisk);
                } else if(!kernel.bytes && dataLen<=(128u<<20)){
                    kernel=Region(dataStart,dataLen);
                }
            } else if(name=="RAMDISK" || name=="INIT_BOOT" || name=="INIT_BOOT_A" ||
                      name=="RECOVERY_RAMDISK"){
                if(!ramdisk.bytes && dataLen<=(256u<<20)){
                    auto head=image.read(dataStart,8);
                    if(std::memcmp(head.data(),"ANDROID!",8)==0)
                        parseAndroidSubimage(image,dataStart,dataLen,kernel,ramdisk);
                    else
                        ramdisk=Region(dataStart,dataLen);
                }
            } else if(dataLen>=4096){
                if((name=="UPDATER" || name=="RECOVERY") && !vols[0].bytes)
                    vols[0]=Region(dataStart,dataLen);
                else if((name=="SYSTEM" || name=="SUPER") && !vols[1].bytes)
                    vols[1]=Region(dataStart,dataLen);
                else if(name=="VENDOR" && !vols[2].bytes)
                    vols[2]=Region(dataStart,dataLen);
                else if((name=="PRODUCT" || name=="SYS_PROD" || name=="ODM") && !vols[3].bytes)
                    vols[3]=Region(dataStart,dataLen);
                else if((name=="CUST" || name=="CHIP_PROD" || name=="PRELOAD") && !vols[4].bytes)
                    vols[4]=Region(dataStart,dataLen);
                else if(name=="USERDATA" && !vols[5].bytes)
                    vols[5]=Region(dataStart,dataLen);
            }
        }
        pos=(dataStart+u64(dataLen)+3ULL)&~3ULL;
    }
    if(!modules)return false;
    if(!kernel.bytes)
        throw Error("华为 UPDATE.APP 中未找到可用的 KERNEL/BOOT 启动内核");
    boot.linuxImage=kernel;
    boot.initrd=ramdisk;
    boot.volumes=vols;
    boot.huaweiUpdate=true;
    return true;
}
} // namespace layer
