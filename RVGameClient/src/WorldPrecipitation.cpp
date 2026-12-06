#include "pch.h"
#include "WorldPrecipitation.h"
#include "WeatherParticles.h"
#include "Voice.h"
#include "Logger.h"
#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"
#include <array>
#include <vector>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <unordered_map>

using namespace CG;
namespace {
using namespace WeatherParticles;
// Only game-thread calls touch these objects. A serial-checked reference prevents
// reading a destroyed actor/component when a streamed world reuses its object slot.
template<class T> struct Ref {
    // serial 0 = the engine had not numbered the object yet. It numbers it the first time anything takes a
    // weak reference - a particle component as soon as it plays - so a 0 is adopted once, not compared:
    // comparing it dropped every rain emitter right after the barge (0 of 64 raining, owner 2026-11-02).
    T* pointer=nullptr; int index=-1; mutable int serial=0;
    void Set(T* p) {
        pointer=p; index=p ? p->InternalIndex : -1;
        auto* item=p ? UObject::GetGlobalObjects().GetItemByIndex(index) : nullptr;
        serial=item ? item->SerialNumber : 0;
    }
    T* Get() const {
        auto& objects=UObject::GetGlobalObjects();
        if (index<0 || index>=objects.Count()) return nullptr;
        auto* item=objects.GetItemByIndex(index);
        if (!item || item->Object!=pointer || item->IsPendingKill() || item->IsUnreachable()) return nullptr;
        if (serial==0) serial=item->SerialNumber;          // numbered since we took it: adopt the number
        else if (item->SerialNumber!=serial) return nullptr; // the slot holds a different object now
        return pointer;
    }
};
struct Column {
    int x=0,y=0; float surface=0; double checked=-100; bool known=false;
    bool ground=false; FVector hit{},normal{0,0,1};
};
UWorld* currentWorld=nullptr;
Ref<AActor> owner;
Ref<UInstancedStaticMeshComponent> snowMesh,settledSnow;
// Rain has twice snow's emitters so a downpour can use them all (strength 3); light and normal use part.
constexpr int RainEmittersMax=RainEmitters*2;
std::array<Ref<UParticleSystemComponent>,RainEmittersMax> rainEmitters;
int strength=2;   // 1 light, 2 normal, 3 downpour - WorldPrecipitation::SetStrength, from the server's weather line
int rainSized=0;  // the strength the drops were last sized for (0 = not yet, e.g. after a new world)
// Snow the same way as rain (owner, 2026-11-02): the same effect and emitters, drawn with the game's snow-puff
// material and slowed down - the instanced-sphere flakes read as bright plastic balls.
std::array<Ref<UParticleSystemComponent>,RainEmitters> snowEmitters;
bool nativeSnowReady=false;
// Drifts down at under a third of the drip's speed. The dilation slows the SPAWNING too: at 0.1 the 7/s
// rate was 0.7 flakes a second per emitter - with 7-unit puffs, "0 flakes falling" (owner 2026-11-03).
constexpr float kSnowTimeDilation=0.3f;
// 22 read as dark grey blobs against the bright sky when looking up (owner 2026-11-03); 14 still reads as a
// flake, and the flakes start 5 m above the camera instead of 9.
constexpr float kSnowFlakeSize=14.0f;
constexpr float kSnowTop=500.0f;
// Seen from below against the bright sky the snow-puff flakes are grey dots - the material shades their
// underside and has no colour or opacity parameter (owner 2026-11-03: "still see this when looking up").
// So the 3D snow is hidden while the camera points steeply up, and back once it looks down again.
constexpr float kSnowHidePitch=30.0f,kSnowShowPitch=22.0f;
float cameraPitch=0;
bool snowHiddenUp=false;
std::array<Ref<UStaticMeshComponent>,GroundPatches> puddles;
// Snow settling on the ground (owner 2026-11-03: "where it sticks on the ground that part becomes snow"):
// one white decal per nearest ground cell, growing while it snows and shrinking once it stops. The game has
// no ground-snow material, so a soft dirt decal is tinted white.
// Small patches, several per ground cell, each at its own spot, appearing at its own point of the build-up and
// growing as more snow settles (owner 2026-11-03: "random small patches ... those same patches get larger" -
// one big patch per cell popped in beside the player while walking).
constexpr int kCoverPerCell=4;
std::array<Ref<UDecalComponent>,GroundPatches*kCoverPerCell> snowCover;
float snowCoverAmount=0;               // the most snow lying on any cell (0 = none anywhere - the cover can stop)
// Snow lying on each ground cell (cell x / y -> 0..1). A cell gains only while snow is really falling on it -
// inside the falling-snow area around the camera (owner 2026-11-03: "only build up where snow has fallen") -
// and melts otherwise. Cells that melt away are dropped.
std::unordered_map<int64_t,float> cellSnow;
inline int64_t CellKey(int x,int y) { return (static_cast<int64_t>(x)<<32)|static_cast<uint32_t>(y); }
double lastCoverTime=0;
constexpr float kCoverHalfDepth=80.0f; // how far above / below the ground the patch projects
std::array<Column,Grid*Grid> columns;
std::vector<FTransform> snowTransforms,settledTransforms;
double nextFrame=0,nextSettings=0,nextGround=0,lastFrame=0;
bool attempted=false,enabled=false,faulted=false;
bool nativeRainReady=false,groundEnabled=true;
// Rain sound on (the patter bed); RVVoiceConfig weather_rain_sound=0 turns it off.
bool rainSoundEnabled=true;
float density=0.8f,meshDiameter=100.0f,planeDiameter=100.0f,flakeScale=1.0f;
float wetCoverage=0,snowCoverage=0;

FTransform Identity() { FTransform t{}; t.Rotation.W=1; t.Scale3D=FVector(1,1,1); return t; }
template<class T> TArray<T> View(std::vector<T>& data) {
    TArray<T> result; result._data=data.data(); result._count=result._max=(int)data.size(); return result;
}
void Reset(UWorld* world) {
    // World teardown owns the old actor. Never dereference old world objects here.
    currentWorld=world;owner={};snowMesh={};settledSnow={};columns={};rainEmitters={};snowEmitters={};puddles={};nativeSnowReady=false;
    snowCover={};snowCoverAmount=0;lastCoverTime=0;rainSized=0;cellSnow.clear();
    snowTransforms.clear();settledTransforms.clear();attempted=faulted=nativeRainReady=false;
    nextFrame=nextGround=lastFrame=0;wetCoverage=snowCoverage=0;
}
UObject* Load(const wchar_t* path) {
    static UKismetSystemLibrary* ksl=UObject::FindObject<UKismetSystemLibrary>();
    static UFunction* make=UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
    static UFunction* load=UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
    if (!ksl || !make || !load) return nullptr;
    UKismetSystemLibrary_MakeSoftObjectPath_Params params{};params.PathString=FString(path);
    ksl->ProcessEvent(make,&params);
    if (!params.ReturnValue.AssetPathName.ComparisonIndex) return nullptr;
    // Same soft-pointer layout used by Weather/HolidayProps in this shipped SDK.
    alignas(8) unsigned char args[0x30]{};*reinterpret_cast<int32_t*>(args)=-1;
    memcpy(args+0x10,&params.ReturnValue,sizeof(FSoftObjectPath));
    ksl->ProcessEvent(load,args);return *reinterpret_cast<UObject**>(args+0x28);
}
void ReadSettings(double time) {
    if (time<nextSettings) return;nextSettings=time+2.0;
    // Fixed for everyone (owner 2026-11-03: on for all players, "ensure a player can't turn it off to cheat"):
    // no RVVoiceConfig key can switch the 3D weather off, thin the rain / snow, shrink the flakes, remove the
    // snow on the ground or mute the rain (which could make footsteps easier to hear). The weather itself
    // still only shows while the server's weather cycle is on.
    const bool was=enabled;
    enabled=true;
    density=0.8f;
    groundEnabled=true;
    rainSoundEnabled=true;
    flakeScale=1.0f;
    if (enabled && !was) { attempted=false;faulted=false; }
}
UInstancedStaticMeshComponent* CreateField(AActor* actor,UStaticMesh* mesh,int count,std::vector<FTransform>& transforms) {
    auto* made=actor->AddComponentByClass(UInstancedStaticMeshComponent::StaticClass(),false,Identity(),false);
    if (!made || !made->IsA(UInstancedStaticMeshComponent::StaticClass())) return nullptr;
    auto* field=static_cast<UInstancedStaticMeshComponent*>(made);
    field->SetMobility(EComponentMobility::Movable);
    field->SetAbsolute(true,true,true);
    field->SetCollisionEnabled(ECollisionEnabled::NoCollision);
    field->SetGenerateOverlapEvents(false);field->SetCastShadow(false);field->SetReceivesDecals(false);
    field->bCanEverAffectNavigation=false;
    if (!field->SetStaticMesh(mesh)) { field->K2_DestroyComponent(field); return nullptr; }
    field->SetForcedLodModel(2);field->SetCullDistances(0,5000);
    transforms.resize(count,Identity());
    for (auto& t:transforms) t.Scale3D=FVector(0,0,0);
    // Borrowed array is only passed to a synchronous const-input engine function;
    // never assign our buffers into an engine-owned TArray/property.
    field->AddInstances(View(transforms),false);
    if (field->GetInstanceCount()!=count) { field->K2_DestroyComponent(field);return nullptr; }
    return field;
}
// These are real surface materials already used by the map's puddle planes.
// Search once at initialization, never once per drop/frame. Holding the material
// on our components keeps it referenced through the normal engine ownership path.
UMaterialInterface* FindPuddleMaterial() {
    auto& objects=UObject::GetGlobalObjects();
    UClass* materialClass=UMaterialInterface::StaticClass();
    for (int i=0;i<objects.Count();++i) {
        auto* item=objects.GetItemByIndex(i);
        if (!item || !item->Object || item->IsPendingKill() || item->IsUnreachable()) continue;
        auto* object=item->Object;
        if (!object->IsA(materialClass)) continue;
        const auto name=object->GetName();
        if (name=="MI_WaterPuddle_Decal01" || name=="MI_WaterPuddle_Decal02" || name=="MI_WaterPuddle_Decal_03")
            return static_cast<UMaterialInterface*>(object);
    }
    return nullptr;
}
extern const FLinearColor kSnowWhite;
UMaterialInterface* TintedCopy(UMaterialInterface* base,UObject* context,const FLinearColor& colour,const char* what,bool* tintedOut);
void BuildSnowCover(AActor* actor) {
    UMaterialInterface* look=nullptr;bool tinted=false;
    // The dirt decals have no colour parameter (2026-11-03 log), so the impact / splat decals are tried first -
    // a scorch or dust mark made white reads as a patch of snow. Every one tried logs its parameters.
    for (const wchar_t* path:{L"/Game/VFX/Gameplay/Impacts/Dust/MI_ClimbImpactDecal.MI_ClimbImpactDecal",
                              L"/Game/VFX/Gameplay/Impacts/Splat/MI_Decal_BurnMarkGeneric.MI_Decal_BurnMarkGeneric",
                              L"/Game/VFX/Gameplay/Impacts/Splat/MI_Decal_BurnMark.MI_Decal_BurnMark",
                              L"/Game/VFX/Environment/Water/Materials/MI_WaterPuddle_Decal01.MI_WaterPuddle_Decal01",
                              L"/Game/Environments/Decals/Materials/ENV_Decal_RoadDirt_01.ENV_Decal_RoadDirt_01",
                              L"/Game/Environments/Decals/Materials/ENV_Decal_Dirt_01.ENV_Decal_Dirt_01"}) {
        auto* asset=Load(path);
        if (!asset || !asset->IsA(UMaterialInterface::StaticClass())) continue;
        look=TintedCopy(static_cast<UMaterialInterface*>(asset),actor,kSnowWhite,"snow cover",&tinted);
        if (tinted) break;
    }
    if (!look || !tinted) { RVLog::Always("Weather3D","snow cover off: no decal that can be made white");return; }
    int madeCount=0;
    for (auto& slot:snowCover) {
        auto* made=actor->AddComponentByClass(UDecalComponent::StaticClass(),false,Identity(),false);
        if (!made || !made->IsA(UDecalComponent::StaticClass())) continue;
        auto* decal=static_cast<UDecalComponent*>(made);
        decal->SetAbsolute(true,true,true);
        decal->DecalSize=FVector(kCoverHalfDepth,100.0f,100.0f);   // 1 m half-size; each patch is scaled to its own size below
        decal->SetDecalMaterial(look);
        decal->SetFadeScreenSize(0);   // never fades out by screen size
        decal->SetVisibility(false,false);
        slot.Set(decal);++madeCount;
    }
    RVLog::Always("Weather3D","snow cover ready: "+std::to_string(madeCount)+" ground patches");
}
void BuildGround(AActor* actor,UStaticMesh* sphere) {
    // Settled snow is off: a squashed sphere in the default material read as a plastic egg on the ground,
    // not snow (owner, 2026-11-02). Puddles are separate and unaffected.
    (void)sphere;
    UMaterialInterface* material=FindPuddleMaterial();
    auto* asset=material ? Load(L"/Engine/BasicShapes/Plane.Plane") : nullptr;
    if (!asset || !asset->IsA(UStaticMesh::StaticClass())) {
        RVLog::Always("Weather3D","puddle material/plane not available in loaded map; native rain impacts remain available");
        return;
    }
    auto* plane=static_cast<UStaticMesh*>(asset);auto bounds=plane->GetBounds();
    planeDiameter=2.0f*(std::max)(bounds.BoxExtent.X,bounds.BoxExtent.Y);
    if (!std::isfinite(planeDiameter) || planeDiameter<1) return;
    int madeCount=0;
    for (auto& slot:puddles) {
        auto* made=actor->AddComponentByClass(UStaticMeshComponent::StaticClass(),false,Identity(),false);
        if (!made || !made->IsA(UStaticMeshComponent::StaticClass())) continue;
        auto* planeComponent=static_cast<UStaticMeshComponent*>(made);
        planeComponent->SetMobility(EComponentMobility::Movable);planeComponent->SetAbsolute(true,true,true);
        planeComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);planeComponent->SetGenerateOverlapEvents(false);
        planeComponent->SetCastShadow(false);planeComponent->SetReceivesDecals(false);planeComponent->bCanEverAffectNavigation=false;
        planeComponent->SetStaticMesh(plane);planeComponent->SetMaterial(0,material);planeComponent->SetVisibility(false,false);
        slot.Set(planeComponent);++madeCount;
    }
    RVLog::Always("Weather3D","ground puddles ready: "+std::to_string(madeCount)+" planes using "+material->GetName());
}
// The clear water-droplet material still drew the drops as dark streaks (owner 2026-11-03: "water color
// that should be blue"). Its parameter names are not known offline, so its own overridden parameters are
// logged once; every colour parameter named like Color / Tint / Albedo is set to a light water blue on a
// dynamic copy, which the emitters then use. No such parameter: the material is used as it is.
// The same goes for the snow cover: a dirt decal turned white. *tintedOut says whether a colour parameter
// was found (a dirt decal left untinted must not be used as snow).
const FLinearColor kWaterBlue(0.55f,0.72f,0.95f,0.6f);
const FLinearColor kSnowWhite(0.80f,0.83f,0.88f,1.0f);   // soft white - full white glared under the snow light
UMaterialInterface* TintedCopy(UMaterialInterface* base,UObject* context,const FLinearColor& colour,const char* what,bool* tintedOut) {
    if (tintedOut) *tintedOut=false;
    if (!base || !base->IsA(UMaterialInstance::StaticClass())) return base;
    auto* instance=static_cast<UMaterialInstance*>(base);
    std::string names;std::vector<FName> colours;
    for (int i=0;i<instance->VectorParameterValues.Count();++i) {
        const auto& v=instance->VectorParameterValues[i];
        std::string n=v.ParameterInfo.Name.GetName(),low=n;
        for (auto& c:low) c=(char)std::tolower((unsigned char)c);
        names+=" colour '"+n+"'";
        if (low.find("color")!=std::string::npos || low.find("colour")!=std::string::npos ||
            low.find("tint")!=std::string::npos || low.find("albedo")!=std::string::npos) colours.push_back(v.ParameterInfo.Name);
    }
    for (int i=0;i<instance->ScalarParameterValues.Count();++i)
        names+=" scalar '"+instance->ScalarParameterValues[i].ParameterInfo.Name.GetName()+"'="+
            std::to_string(instance->ScalarParameterValues[i].ParameterValue);
    RVLog::Always("Weather3D",std::string(what)+" material "+base->GetName()+" parameters:"+(names.empty() ? std::string(" none of its own") : names));
    static UKismetMaterialLibrary* lib=UObject::FindObject<UKismetMaterialLibrary>();
    if (!lib || colours.empty()) return base;
    auto* tinted=lib->CreateDynamicMaterialInstance(context,base,FName(),EMIDCreationFlags::Transient);
    if (!tinted) return base;
    for (const auto& n:colours) tinted->SetVectorParameterValue(n,colour);
    RVLog::Always("Weather3D",std::string(what)+" tinted ("+std::to_string(colours.size())+" colour parameter(s))");
    if (tintedOut) *tintedOut=true;
    return tinted;
}
void BuildNativeRain(AActor* actor) {
    auto* asset=Load(L"/Game/VFX/Environment/Water/ParticleSystem/P_WaterDrip.P_WaterDrip");
    if (!asset || !asset->IsA(UParticleSystem::StaticClass())) {
        RVLog::Always("Weather3D","water particle asset unavailable; rain uses existing fallback, never the dark mesh streaks");return;
    }
    // The falling drop is the effect's first emitter, drawn with MI_LiquidBeamDroplet_02 - a thick liquid made
    // for drinks, which reads as black streaks in daylight (owner, 2026-11-02). The same effect's splash uses
    // the game's clear water-droplet material: the falling drops use that one instead.
    // That water-droplet material is a refraction splash flipbook with no colour parameter (only Opacity /
    // Frames / RefractionDepthBias): stretched into falling drops it read as dark slabs, worst when looking up
    // (owner 2026-11-03). The soft snow-puff material the flakes use is light from every angle, so the drops
    // are drawn with it - thin, pale water streaks - and tinted water blue if it has a colour parameter.
    // The water-droplet material stays the fallback.
    UMaterialInterface* dropMaterial=nullptr;
    auto* puffLook=Load(L"/Game/VFX/Environment/LTE/Snowfall/MI_SnowPuff.MI_SnowPuff");
    if (puffLook && puffLook->IsA(UMaterialInterface::StaticClass())) {
        dropMaterial=TintedCopy(static_cast<UMaterialInterface*>(puffLook),actor,kWaterBlue,"rain drop (snow-puff)",nullptr);
        RVLog::Always("Weather3D","rain drops use the soft snow-puff material (pale streaks)");
    } else {
        auto* waterLook=Load(L"/Game/VFX/Gameplay/Impacts/Water/MI_FB_Water_Droplets1.MI_FB_Water_Droplets1");
        dropMaterial=waterLook && waterLook->IsA(UMaterialInterface::StaticClass()) ? static_cast<UMaterialInterface*>(waterLook) : nullptr;
        RVLog::Always("Weather3D",dropMaterial ? "snow-puff material missing - rain drops use the water-droplet material" : "no drop material found - rain drops keep the effect's own look");
    }
    int madeCount=0;
    for (auto& slot:rainEmitters) {
        auto* made=actor->AddComponentByClass(UParticleSystemComponent::StaticClass(),false,Identity(),false);
        if (!made || !made->IsA(UParticleSystemComponent::StaticClass())) continue;
        auto* effect=static_cast<UParticleSystemComponent*>(made);
        effect->SetAutoActivate(false);effect->SetActive(false,false);effect->SetAbsolute(true,true,true);
        effect->SetTemplate(static_cast<UParticleSystem*>(asset));
        if (dropMaterial) effect->SetMaterial(0,dropMaterial);   // emitter 0 = the falling drop
        effect->SetFloatParameter(FName("Spawn Rate"),0);
        // Bigger than the asset's own 3 x 60 drip. 4 x 90 read
        // as long thin streaks (owner 2026-11-03: "streaks, not water droplets"): shorter and a little thicker.
        effect->SetVectorParameter(FName("Initial Size"),FVector(4.5f,28.0f,0));   // a thin soft streak with the puff look
        effect->SetVectorParameter(FName("Ripple Size"),FVector(26.0f,26.0f,26.0f));
        effect->SetColorParameter(FName("Color"),kWaterBlue);   // the particle colour too, if the effect exposes one
        effect->SetVisibility(false,false);slot.Set(effect);++madeCount;
    }
    nativeRainReady=madeCount>0;
    RVLog::Always("Weather3D","water rain ready: "+std::to_string(madeCount)+" emitters; native collision splash/ripple events; no opaque rain meshes");
}
void BuildNativeSnow(AActor* actor) {
    auto* asset=Load(L"/Game/VFX/Environment/Water/ParticleSystem/P_WaterDrip.P_WaterDrip");
    auto* look=Load(L"/Game/VFX/Environment/LTE/Snowfall/MI_SnowPuff.MI_SnowPuff");
    if (!asset || !asset->IsA(UParticleSystem::StaticClass()) || !look || !look->IsA(UMaterialInterface::StaticClass())) {
        RVLog::Always("Weather3D","snow effect or snow-puff material unavailable; snow keeps the mesh flakes");return;
    }
    auto* snowLook=static_cast<UMaterialInterface*>(look);
    int madeCount=0;
    for (auto& slot:snowEmitters) {
        auto* made=actor->AddComponentByClass(UParticleSystemComponent::StaticClass(),false,Identity(),false);
        if (!made || !made->IsA(UParticleSystemComponent::StaticClass())) continue;
        auto* effect=static_cast<UParticleSystemComponent*>(made);
        effect->SetAutoActivate(false);effect->SetActive(false,false);effect->SetAbsolute(true,true,true);
        effect->SetTemplate(static_cast<UParticleSystem*>(asset));
        effect->SetMaterial(0,snowLook);   // the falling particle: a snow puff, not a water drop
        effect->SetMaterial(2,snowLook);   // Splash: do not leave the water material on snow impacts
        effect->SetMaterial(3,snowLook);   // Droplets: a puff of snow too
        effect->CustomTimeDilation=kSnowTimeDilation;
        effect->SetFloatParameter(FName("Spawn Rate"),0);
        effect->SetVectorParameter(FName("Initial Size"),FVector(kSnowFlakeSize,kSnowFlakeSize,0));   // round flakes, not streaks
        effect->SetVectorParameter(FName("Ripple Size"),FVector(0,0,0));        // no water rings in snow
        effect->SetVisibility(false,false);slot.Set(effect);++madeCount;
    }
    nativeSnowReady=madeCount>0;
    RVLog::Always("Weather3D","snow ready: "+std::to_string(madeCount)+" emitters with the snow-puff material, slowed to "+std::to_string((int)(kSnowTimeDilation*100))+"%");
}
bool Build(UWorld* world) {
    if (attempted) return false;attempted=true;
    auto* asset=Load(L"/Engine/BasicShapes/Sphere.Sphere");
    if (!asset || !asset->IsA(UStaticMesh::StaticClass())) {
        RVLog::Always("Weather3D","sphere mesh unavailable; using existing weather");return false;
    }
    auto* mesh=static_cast<UStaticMesh*>(asset);
    auto bounds=mesh->GetBounds();meshDiameter=2.0f*(std::max)({bounds.BoxExtent.X,bounds.BoxExtent.Y,bounds.BoxExtent.Z});
    if (!std::isfinite(meshDiameter) || meshDiameter<1) return false;
    auto* gs=UObject::FindObject<UGameplayStatics>();if (!gs) return false;
    AActor* actor=gs->BeginDeferredActorSpawnFromClass(world,AActor::StaticClass(),Identity(),ESpawnActorCollisionHandlingMethod::AlwaysSpawn,nullptr);
    if (!actor) return false;
    actor=gs->FinishSpawningActor(actor,Identity());if (!actor) return false;
    owner.Set(actor);actor->SetActorEnableCollision(false);actor->SetActorHiddenInGame(false);
    snowMesh.Set(CreateField(actor,mesh,Grid*Grid*SnowPerCell,snowTransforms));
    // The flakes were Unreal's plain default material: shiny white balls, not snow (owner, 2026-11-02).
    // The Snowball Fight snow machines' own snow-puff material instead. If the engine cannot draw it on
    // instanced meshes it falls back to the default look again - the log says which one is in use.
    if (auto* flakes=snowMesh.Get()) {
        auto* look=Load(L"/Game/VFX/Environment/LTE/Snowfall/MI_SnowPuff.MI_SnowPuff");
        if (look && look->IsA(UMaterialInterface::StaticClass())) {
            flakes->SetMaterial(0,static_cast<UMaterialInterface*>(look));
            RVLog::Always("Weather3D",std::string("snow flakes use ")+(flakes->GetMaterial(0)==look ? "the game's snow-puff material" : "the default material (snow-puff refused)"));
        } else RVLog::Always("Weather3D","snow-puff material not found - snow flakes keep the default material");
    }
    if (!snowMesh.Get()) {
        actor->K2_DestroyActor();owner={};snowMesh={};
        RVLog::Always("Weather3D","instance creation failed; using existing weather");return false;
    }
    BuildNativeRain(actor);BuildNativeSnow(actor);BuildGround(actor,mesh);BuildSnowCover(actor);
    RVLog::Always("Weather3D","world precipitation ready: native water rain / snow-puff particles (392 mesh flakes if unavailable); up to 16 puddles; ground snow disabled");
    return true;
}
void RoofSamples(UWorld* world,APlayerController* player,const FVector& camera,double time) {
    static auto* ksl=UObject::FindObject<UKismetSystemLibrary>();
    if (!ksl) return;
    const int centreX=Cell(camera.X),centreY=Cell(camera.Y);
    // Align to world cells and reuse samples for cells that remain in view.
    auto previous=columns;
    for (int y=0;y<Grid;++y) for (int x=0;x<Grid;++x) {
        int cx=centreX+x-Grid/2,cy=centreY+y-Grid/2,i=y*Grid+x;
        if (columns[i].x==cx && columns[i].y==cy && columns[i].known) continue;
        columns[i]={cx,cy,0,-100,false};
        for (const auto& old:previous)
            if (old.known && old.x==cx && old.y==cy) { columns[i]=old;break; }
    }
    // Four scene queries per 30 Hz update, independent of render FPS. Visibility
    // traces cover roofs/ground; collision quality depends on the map's collision.
    for (int n=0;n<4;++n) {
        auto it=std::min_element(columns.begin(),columns.end(),[](const Column& a,const Column& b){return a.checked<b.checked;});
        if (time-it->checked<0.4) break;
        auto anchor=Sample(it->x,it->y,0,false,0,camera.Z,1,1);
        float x=anchor.x,y=anchor.y;
        FHitResult hit{};std::vector<AActor*> ignored{owner.Get()};
        if (player->AcknowledgedPawn) ignored.push_back(player->AcknowledgedPawn);
        // The Visibility channel, as the first version had: a static-objects trace (2026-11-02, for puddles)
        // also hit invisible collision high over the city, so every cell had its "roof" above the camera
        // and no rain fell at all (0 of 64 emitters). Our own character is still ignored.
        bool blocked=ksl->LineTraceSingle(world,FVector(x,y,camera.Z+60000),FVector(x,y,camera.Z-2400),
            ETraceTypeQuery::TraceTypeQuery1,false,View(ignored),EDrawDebugTrace::None,&hit,true,FLinearColor(),FLinearColor(),0);
        it->surface=blocked ? hit.ImpactPoint.Z : camera.Z-2400;
        it->ground=blocked && !hit.bStartPenetrating && hit.ImpactNormal.Z>0.92f;
        it->hit=FVector(x,y,it->surface);
        it->normal=blocked ? FVector(hit.ImpactNormal.X,hit.ImpactNormal.Y,hit.ImpactNormal.Z) : FVector(0,0,1);
        it->known=true;it->checked=time;
    }
}
std::array<int,Grid*Grid> NearestColumns(const FVector& camera) {
    std::array<int,Grid*Grid> order{};
    for (int i=0;i<Grid*Grid;++i) order[i]=i;
    auto distance=[&](int i) {float x=(columns[i].x+0.5f)*CellSize-camera.X,y=(columns[i].y+0.5f)*CellSize-camera.Y;return x*x+y*y;};
    std::stable_sort(order.begin(),order.end(),[&](int a,int b){return distance(a)<distance(b);});
    return order;
}
// useCount: how many of the set may fall (the strength); rate: drops / flakes a second each (the asset caps
// it at 10); topOffset: how far above the camera they start.
// Returns how many are falling here (0 = under a roof / nothing in range).
template<size_t N>
int UpdateEmitters(std::array<Ref<UParticleSystemComponent>,N>& set,const char* what,double& nextSay,
                    float amount,const FVector& camera,double time,int useCount,float rate,float topOffset) {
    const auto order=NearestColumns(camera);
    const auto phase=static_cast<uint32_t>(time*12.0);
    int activeCount=0;
    for (int i=0;i<(int)N;++i) {
        auto* effect=set[i].Get();if (!effect) continue;
        // More emitters than grid cells: the nearest cells get a second one (its own seed, so its own spot).
        auto& col=columns[order[EmitterColumnRank(i)]];
        float top=camera.Z+topOffset;
        float dx=(col.x+0.5f)*CellSize-camera.X,dy=(col.y+0.5f)*CellSize-camera.Y;
        bool active=amount>0.001f && i<useCount && col.known && time-col.checked<1 &&
            col.surface<top-50 && dx*dx+dy*dy<1400.0f*1400.0f;
        if (!active) { effect->SetFloatParameter(FName("Spawn Rate"),0);effect->SetActive(false,false);effect->SetVisibility(false,false);continue; }
        // The authored emitter uses WORLD space. Move only the source around the
        // cell; already-spawned drops continue falling at their original positions.
        uint32_t seed=Seed(col.x,col.y,i)^phase*2654435761u;
        float x=(col.x+0.15f+0.7f*Hash(seed))*CellSize,y=(col.y+0.15f+0.7f*Hash(seed+1))*CellSize;
        FHitResult ignored{};
        effect->K2_SetWorldLocationAndRotation(FVector(x,y,top),FRotator(),false,&ignored,true);
        effect->SetFloatParameter(FName("Spawn Rate"),rate);
        effect->SetVisibility(true,false);effect->SetActive(true,false);
        ++activeCount;
    }
    // Every 10 s while it rains / snows: how many emitters are really on here (none = no ground found under
    // them, or out of range), so "we see no rain" can be read from the log.
    if (amount>0.001f && time>=nextSay) {
        nextSay=time+10.0;
        const auto& closest=columns[order[0]];
        static const char* const kStrengthName[]={"","light","normal","downpour"};
        RVLog::Always("Weather3D",std::string(what)+" ("+kStrengthName[std::clamp(strength,1,3)]+"): "+std::to_string(activeCount)+" of "+
            std::to_string(useCount)+" emitters raining, rate "+
            std::to_string((int)rate)+"/s each, amount "+std::to_string((int)(amount*100))+"%; nearest cell "+
            (closest.known ? "surface "+std::to_string((int)(closest.surface-camera.Z))+" from the camera"+(time-closest.checked<1 ? "" : " (stale)") : std::string("not checked yet")));
    }
    return activeCount;
}
double nextRainSay=0,nextSnowSay=0;
int rainFalling=0;   // rain emitters falling around the camera this frame (the sound's "under a roof" check)
float rainRateNow=0; // drops a second per emitter this frame (0 while the rain is still fading in)
double rainDropsSince=0;   // when drops first really fell here (0 = not yet) - the sound waits for them
// Strength from the server's weather line: light uses fewer emitters at a lower rate, normal is the old rain,
// a downpour twice the emitters at the asset's top rate with longer drops.
void UpdateNativeRain(float amount,const FVector& camera,double time) {
    const int s=std::clamp(strength,1,3);
    const int use=s==1 ? 40 : s==2 ? RainEmitters : RainEmittersMax;
    // A little more of it, the same look (owner 2026-11-03: "more visible ... while keeping it the same").
    const float rate=s==1 ? 5.0f*amount : s==2 ? (std::min)(10.0f,RainRate(amount,density)*9.0f/7.0f) : 10.0f*amount;
    if (s!=rainSized) {
        rainSized=s;
        const FVector size=s==3 ? FVector(5.5f,38.0f,0) : FVector(4.5f,28.0f,0);   // a bit larger than 4x32 / 3.5x22
        for (auto& slot:rainEmitters) if (auto* effect=slot.Get()) effect->SetVectorParameter(FName("Initial Size"),size);
    }
    rainFalling=UpdateEmitters(rainEmitters,"rain",nextRainSay,amount,camera,time,use,rate,900.0f);
    rainRateNow=rate;
}
// The sound of the rain (owner 2026-11-03: "water droplet sounds"). The game has no rain loop, so its own
// water sounds are used: a steady patter bed (the light-water point source; the waterfall for a downpour),
// restarted whenever it ends, plus the sewer's cave drips at random for single drops. Played through the
// game's sound classes, so the player's own volume settings apply. Quieter under a roof (no rain falling
// around the camera). Snow is silent.
Ref<UAudioComponent> rainBed;
int rainBedKind=0;                      // 1 = light water, 3 = waterfall (downpour)
std::array<USoundBase*,9> drips{};
bool rainSoundsLoaded=false;
double nextDrip=0,nextBedCheck=0;
uint32_t dripSeed=0x2468ace1u;
USoundBase* LoadSound(const wchar_t* path) {
    auto* asset=Load(path);
    return asset && asset->IsA(USoundBase::StaticClass()) ? static_cast<USoundBase*>(asset) : nullptr;
}
void StopRainSound(float fade) {
    if (auto* bed=rainBed.Get()) bed->FadeOut(fade,0.0f,EAudioFaderCurve::Linear);
    rainBed={};rainBedKind=0;
}
void UpdateRainSound(UWorld* world,float amount,double time) {
    static UGameplayStatics* gs=UObject::FindObject<UGameplayStatics>();
    if (!gs || !world) return;
    if (amount<=0.01f) { rainDropsSince=0;if (rainBedKind) StopRainSound(2.0f);return; }
    // Not before the first drops (owner 2026-11-03: "it plays before the first rain drop"): the patter starts once
    // rain is really falling around the camera (a drop a second or more) and about a second has passed for the
    // drops to reach the ground. Once playing it stays, quieter under a roof, until the rain stops.
    if (!rainBedKind) {
        if (rainFalling<=0 || rainRateNow<1.0f) { rainDropsSince=0;return; }
        if (!rainDropsSince) rainDropsSince=time;
        if (time-rainDropsSince<1.0) return;
    }
    if (!rainSoundsLoaded) {
        rainSoundsLoaded=true;int found=0;
        for (int i=0;i<(int)drips.size();++i) {
            const std::wstring path=L"/Game/Audio/Assets/ENV/Sewer/cave_drip_0"+std::to_wstring(i+1)+L".cave_drip_0"+std::to_wstring(i+1);
            drips[i]=LoadSound(path.c_str());found+=drips[i]!=nullptr;
        }
        RVLog::Always("Weather3D","rain sound: "+std::to_string(found)+" drip sound(s) found");
    }
    const int s=std::clamp(strength,1,3);
    const float shelter=rainFalling>0 ? 1.0f : 0.4f;
    // The light-water patter for every strength, louder for a downpour - the first version, which the owner
    // liked, and "give the heavier downpour the same setup" (2026-11-03). The single cave drips are off: they
    // were the loud plops.
    const float volume=amount*(s==1 ? 0.35f : s==2 ? 0.55f : 0.8f)*shelter;
    const int kind=1;
    auto* bed=rainBed.Get();
    if (!bed || kind!=rainBedKind) {
        if (bed) bed->FadeOut(1.5f,0.0f,EAudioFaderCurve::Linear);
        rainBed={};rainBedKind=kind;
        USoundBase* sound=LoadSound(kind==3 ? L"/Game/Audio/Assets/ENV/Hexany/PS/ENV_waterfall_PS_01.ENV_waterfall_PS_01"
                                            : L"/Game/Audio/Assets/ENV/Hexany/PS/ENV_Water_PS_Light_Water_01.ENV_Water_PS_Light_Water_01");
        if (sound) {
            if (auto* made=gs->SpawnSound2D(world,sound,volume,1.0f,0.0f,nullptr,false,false)) {
                made->FadeIn(3.0f,1.0f,0.0f,EAudioFaderCurve::Linear);
                rainBed.Set(made);
                RVLog::Always("Weather3D",std::string("rain sound: ")+(kind==3 ? "downpour (waterfall) bed" : "patter (light water) bed")+" playing");
            }
        } else RVLog::Always("Weather3D","rain sound: bed sound not found");
        bed=rainBed.Get();
    }
    if (bed && time>=nextBedCheck) {
        nextBedCheck=time+0.5;
        bed->SetVolumeMultiplier(volume);
        if (!bed->IsPlaying()) bed->Play(0.0f);   // the sound is not a loop: start it again
    }
    constexpr bool kDrips=false;   // see above
    if (kDrips && time>=nextDrip) {
        auto rnd=[]{ dripSeed=dripSeed*1664525u+1013904223u; return (dripSeed>>8)/16777216.0f; };
        const float gapMin=s==1 ? 0.6f : s==2 ? 0.3f : 0.15f, gapSpan=s==1 ? 1.0f : s==2 ? 0.6f : 0.35f;
        nextDrip=time+gapMin+gapSpan*rnd();
        if (USoundBase* drip=drips[(size_t)(rnd()*drips.size())%drips.size()])
            gs->PlaySound2D(world,drip,volume*(0.25f+0.2f*rnd()),0.9f+0.25f*rnd(),0.0f,nullptr,nullptr,false);
    }
}
void UpdateNativeSnow(float amount,const FVector& camera,double time) {
    if (amount>0.001f) for (auto& slot:snowEmitters) if (auto* effect=slot.Get())
        effect->SetVectorParameter(FName("Initial Size"),FVector(kSnowFlakeSize*flakeScale,kSnowFlakeSize*flakeScale,0));
    const int s=std::clamp(strength,1,3);
    // Snow at up to the effect's top rate (10/s): the slower clock would otherwise thin it out. It starts
    // lower than rain, so looking up shows a few flakes close by, not a sky full of grey dots.
    const float rate=(std::min)(10.0f,RainRate(amount,density)*10.0f/7.0f)*(s==1 ? 0.5f : 1.0f);
    UpdateEmitters(snowEmitters,"snow",nextSnowSay,amount,camera,time,s==1 ? 32 : RainEmitters,rate,kSnowTop);
    // Looking up: hide the flakes (two angles, so it does not flicker at one). They keep falling unseen.
    if (cameraPitch>kSnowHidePitch) snowHiddenUp=true;
    else if (cameraPitch<kSnowShowPitch) snowHiddenUp=false;
    if (snowHiddenUp) for (auto& slot:snowEmitters) if (auto* effect=slot.Get()) effect->SetVisibility(false,false);
}
FTransform GroundTransform(const Column& col,float width,float depth,float thickness) {
    auto t=Identity();
    float nx=col.normal.X,ny=col.normal.Y,nz=col.normal.Z;
    float norm=std::sqrt(nx*nx+ny*ny+(1+nz)*(1+nz));
    if (norm>0.001f) {t.Rotation.X=-ny/norm;t.Rotation.Y=nx/norm;t.Rotation.W=(1+nz)/norm;}
    t.Translation=FVector(col.hit.X+nx*1.5f,col.hit.Y+ny*1.5f,col.hit.Z+nz*1.5f);
    t.Scale3D=FVector(width,depth,thickness);return t;
}
void UpdateGround(float rain,float snow,const FVector& camera,double time) {
    if (time<nextGround) return;nextGround=time+0.2; // settled surfaces need only 5 Hz
    auto order=NearestColumns(camera);
    {
        const float dt=lastCoverTime ? (float)std::clamp(time-lastCoverTime,0.0,1.0) : 0.0f;lastCoverTime=time;
        // Each cell builds over about three minutes of snow falling ON IT and stays as the match goes on: it melts
        // over about five minutes once snow stops falling there (owner 2026-11-03: "stick to the ground like real
        // snow" / "only where snow has fallen"). "Falling on it" = the same area the snow emitters cover.
        if (dt>0) {
            std::vector<int64_t> snowedOn;
            if (snow>0.01f)
                for (const auto& col:columns) {
                    const float cx=(col.x+0.5f)*CellSize-camera.X,cy=(col.y+0.5f)*CellSize-camera.Y;
                    if (!col.known || time-col.checked>=1.0 || cx*cx+cy*cy>=1400.0f*1400.0f) continue;
                    float& v=cellSnow[CellKey(col.x,col.y)];
                    v=(std::min)(1.0f,v+dt*snow/180.0f);
                    snowedOn.push_back(CellKey(col.x,col.y));
                }
            snowCoverAmount=0;
            for (auto it=cellSnow.begin();it!=cellSnow.end();) {
                if (std::find(snowedOn.begin(),snowedOn.end(),it->first)==snowedOn.end()) it->second-=dt/300.0f;
                if (it->second<=0) { it=cellSnow.erase(it);continue; }
                snowCoverAmount=(std::max)(snowCoverAmount,it->second);
                ++it;
            }
        }
        for (int i=0;i<(int)snowCover.size();++i) {
            auto* decal=snowCover[i].Get();if (!decal) continue;
            auto& col=columns[order[i/kCoverPerCell]];
            const int k=i%kCoverPerCell;
            // Everything about a patch comes from its cell and its number, so it keeps its spot, its size and
            // its turn while the player moves - nothing is reshuffled.
            const uint32_t seed=Seed(col.x,col.y,40+k);
            const float px=(col.x+0.1f+0.8f*Hash(seed))*CellSize,py=(col.y+0.1f+0.8f*Hash(seed+1))*CellSize;
            const auto lying=cellSnow.find(CellKey(col.x,col.y));
            const float here=lying==cellSnow.end() ? 0.0f : lying->second;   // this cell's own snow
            const float appearAt=0.6f*Hash(seed+2);            // some patches show early, some only later
            const float grow=here<=appearAt ? 0.0f : (here-appearAt)/(1.0f-appearAt);
            float dx=px-camera.X,dy=py-camera.Y;
            float edge=std::clamp((1800.0f-std::sqrt(dx*dx+dy*dy))/400.0f,0.0f,1.0f);
            bool show=groundEnabled && grow>0.02f && col.known && col.ground && time-col.checked<1.0 && edge>0;
            if (show) {
                const float radius=(40.0f+60.0f*Hash(seed+3))*(0.4f+1.6f*grow)*edge;   // 0.4-1 m to start, up to ~2 m
                FHitResult ignored{};
                decal->K2_SetWorldLocationAndRotation(FVector(px,py,col.hit.Z),FRotator{-90.0f,360.0f*Hash(seed+4),0.0f},false,&ignored,true);
                decal->SetWorldScale3D(FVector(1.0f,radius/100.0f,radius/100.0f*(0.7f+0.5f*Hash(seed+5))));
            }
            decal->SetVisibility(show,false);
        }
    }
    for (int i=0;i<GroundPatches;++i) {
        auto& col=columns[order[i]];
        float dx=col.hit.X-camera.X,dy=col.hit.Y-camera.Y,dz=col.hit.Z-camera.Z;
        float distance=std::sqrt(dx*dx+dy*dy+dz*dz);
        float edge=std::clamp((1600.0f-distance)/400.0f,0.0f,1.0f);
        bool allowed=groundEnabled && col.known && col.ground && time-col.checked<1.0 && edge>0;
        uint32_t seed=Seed(col.x,col.y,0);
        if (auto* puddle=puddles[i].Get()) {
            bool show=allowed && rain>0.001f && wetCoverage>0.001f;
            if (show) {
                float scale=std::sqrt(wetCoverage)*rain*edge;
                float width=(90+100*Hash(seed+21))*scale/planeDiameter;
                auto transform=GroundTransform(col,width,width*(0.65f+0.25f*Hash(seed+22)),1);
                FHitResult ignored{};puddle->K2_SetWorldTransform(transform,false,&ignored,true);
            }
            puddle->SetVisibility(show,false);
        }
        if (i<(int)settledTransforms.size()) {
            if (allowed && snow>0.001f && snowCoverage>0.001f) {
                float scale=std::sqrt(snowCoverage)*snow*edge;
                float width=(45+65*Hash(seed+23))*scale/meshDiameter;
                settledTransforms[i]=GroundTransform(col,width,width*(0.7f+0.3f*Hash(seed+24)),(1+3*snowCoverage)*snow/meshDiameter);
            } else {settledTransforms[i]=Identity();settledTransforms[i].Scale3D=FVector(0,0,0);}
        }
    }
    if (auto* field=settledSnow.Get()) {
        bool show=groundEnabled && snow>0.001f;
        if (show && !field->BatchUpdateInstancesTransforms(0,View(settledTransforms),true,true,true)) show=false;
        field->SetVisibility(show,false);
    }
}
void UpdateField(UInstancedStaticMeshComponent* field,std::vector<FTransform>& transforms,bool snow,float amount,const FVector& camera,double time) {
    if (amount<=0.001f) { field->SetVisibility(false,false);return; }
    const int count=snow ? SnowPerCell : RainPerCell;
    for (int c=0;c<Grid*Grid;++c) for (int p=0;p<count;++p) {
        auto& col=columns[c];auto point=Sample(col.x,col.y,p,snow,time,camera.Z,amount,density);
        auto& transform=transforms[c*count+p];transform=Identity();
        transform.Translation=FVector(point.x,point.y,point.z);
        float dx=point.x-camera.X,dy=point.y-camera.Y,dz=point.z-camera.Z;
        bool visible=col.known && time-col.checked<1.0 && LandingVisible(point.z,point.length*flakeScale*0.5f,col.surface) &&
            dx*dx+dy*dy+dz*dz>100.0f*100.0f; // keep drops out of the lens
        if (visible) {
            transform.Rotation.Y=std::sin(point.tilt/2);transform.Rotation.W=std::cos(point.tilt/2);
            transform.Scale3D=FVector(point.size*flakeScale/meshDiameter,point.size*flakeScale/meshDiameter,point.length*flakeScale/meshDiameter);
        } else transform.Scale3D=FVector(0,0,0);
    }
    if (!field->BatchUpdateInstancesTransforms(0,View(transforms),true,true,true)) {
        field->SetVisibility(false,false);faulted=true;
        RVLog::Always("Weather3D","batch update failed; using existing weather");return;
    }
    field->SetVisibility(true,false);
}
bool TickImpl(UWorld* world,APlayerController* player,float rain,float snow,double time) {
    if (world!=currentWorld) Reset(world);
    ReadSettings(time);
    if (!enabled || !world || !player || !player->PlayerCameraManager || faulted) { WorldPrecipitation::Hide(world);return false; }
    if (rain<=0.001f && snow<=0.001f) {
        wetCoverage=snowCoverage=0;
        if (snowCoverAmount<=0.01f || !owner.Get()) { WorldPrecipitation::Hide(world);return true; }
        // Dry now, but snow is still lying on the ground: nothing falls, the patches stay and melt slowly.
        for (auto& slot:rainEmitters) if (auto* effect=slot.Get()) { effect->SetFloatParameter(FName("Spawn Rate"),0);effect->SetActive(false,false);effect->SetVisibility(false,false); }
        for (auto& slot:snowEmitters) if (auto* effect=slot.Get()) { effect->SetFloatParameter(FName("Spawn Rate"),0);effect->SetActive(false,false);effect->SetVisibility(false,false); }
        for (auto& slot:puddles) if (auto* puddle=slot.Get()) puddle->SetVisibility(false,false);
        if (rainBedKind) StopRainSound(2.0f);
        const FVector camera=player->PlayerCameraManager->GetCameraLocation();
        if (!std::isfinite(camera.X) || !std::isfinite(camera.Y) || !std::isfinite(camera.Z)) return true;
        RoofSamples(world,player,camera,time);
        UpdateGround(0,0,camera,time);
        return true;
    }
    if ((!owner.Get() || !snowMesh.Get()) && !Build(world)) return false;
    if (rain>0.001f && !nativeRainReady) { WorldPrecipitation::Hide(world);return false; }
    if (time<nextFrame) return true;nextFrame=time+1.0/30.0;
    float dt=lastFrame ? float(time-lastFrame) : 0;lastFrame=time;
    wetCoverage=GroundCoverage(wetCoverage,rain,dt);snowCoverage=GroundCoverage(snowCoverage,snow,dt);
    const FVector camera=player->PlayerCameraManager->GetCameraLocation();
    cameraPitch=player->PlayerCameraManager->GetCameraRotation().Pitch;
    if (!std::isfinite(camera.X) || !std::isfinite(camera.Y) || !std::isfinite(camera.Z)) { WorldPrecipitation::Hide(world);return false; }
    RoofSamples(world,player,camera,time);
    UpdateNativeRain(rain,camera,time);
    UpdateRainSound(world,rainSoundEnabled ? rain : 0.0f,time);   // off: an already-playing bed fades out
    if (nativeSnowReady) {
        if (auto* field=snowMesh.Get()) field->SetVisibility(false,false);
        UpdateNativeSnow(snow,camera,time);
    } else UpdateField(snowMesh.Get(),snowTransforms,true,snow,camera,time);
    UpdateGround(rain,snow,camera,time);
    return !faulted;
}
}
static void HideImpl(UWorld* world) {
    if (world!=currentWorld) { Reset(world);return; }
    auto off=[](UParticleSystemComponent* effect) {
        effect->SetFloatParameter(FName("Spawn Rate"),0);effect->SetActive(false,false);effect->SetVisibility(false,false);
    };
    for (auto& slot:rainEmitters) if (auto* effect=slot.Get()) off(effect);
    for (auto& slot:snowEmitters) if (auto* effect=slot.Get()) off(effect);
    for (auto& slot:puddles) if (auto* puddle=slot.Get()) puddle->SetVisibility(false,false);
    for (auto& slot:snowCover) if (auto* decal=slot.Get()) decal->SetVisibility(false,false);
    if (auto* field=settledSnow.Get()) field->SetVisibility(false,false);
    if (auto* field=snowMesh.Get()) field->SetVisibility(false,false);
    if (rainBedKind) StopRainSound(2.0f);   // weather off / no rain: the patter fades out
}
void WorldPrecipitation::SetStrength(int value) { strength=std::clamp(value,1,3); }
void WorldPrecipitation::Hide(UWorld* world) {
    // Weather.cpp also calls Hide directly (off, missing pawn, travel). Those calls
    // are outside TickGuarded, so protect this engine-call path as well.
    __try { HideImpl(world); }
    __except (EXCEPTION_EXECUTE_HANDLER) { faulted=true; }
}
static bool TickGuarded(UWorld* world,APlayerController* player,float rain,float snow,double time) {
    __try { return TickImpl(world,player,rain,snow,time); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted=true;
        return false;
    }
}
bool WorldPrecipitation::Tick(UWorld* world,APlayerController* player,float rain,float snow,double time) {
    const bool wasFaulted=faulted;
    const bool ok=TickGuarded(world,player,rain,snow,time);
    if (!wasFaulted && faulted)
        RVLog::Always("Weather3D","engine call failed; 3D precipitation disabled for this world");
    return ok;
}
