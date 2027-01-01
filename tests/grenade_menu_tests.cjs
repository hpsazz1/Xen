'use strict';

// 执行生产页面内的真实函数；DOM只替身，不启动HTTP、浏览器或游戏输入。
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const html = fs.readFileSync(path.join(__dirname, '..', 'Xen', 'grenade_web', 'page.html'), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)?.[1];
assert.ok(script, '生产OBS菜单必须包含可执行脚本');
const createStorage = () => {
    const values=new Map();
    return {values,getItem:key=>values.has(key)?values.get(key):null,
        setItem:(key,value)=>values.set(key,String(value)),removeItem:key=>values.delete(key),clear:()=>values.clear()};
};
const node = (initialClasses='') => {
    const classes=new Set(initialClasses.split(/\s+/).filter(Boolean)),attributes=new Map();
    return {dataset:{},classList:{
        toggle(name,force){const active=force===undefined?!classes.has(name):Boolean(force);
            if(active)classes.add(name);else classes.delete(name);return active;},
        add(name){classes.add(name);},remove(name){classes.delete(name);},contains(name){return classes.has(name);}},
        listeners:{},addEventListener(type,fn){this.listeners[type]=fn;},querySelectorAll(){return [];},replaceChildren(...children){this.children=children;},append(){},
        setAttribute(name,value){attributes.set(name,String(value));},
        getAttribute(name){return attributes.has(name)?attributes.get(name):null;},
        innerHTML:'',textContent:'',disabled:false};
};
// 页面可像真实重载一样共享 localStorage，但每次都在新的 vm 上下文执行生产脚本。
const createPage = sharedStorage => {
    const storage=sharedStorage||createStorage();
    const nodes=new Map(),requests=[],clock={now:100};
    const document={hidden:false,getElementById(id){
        if(!nodes.has(id))nodes.set(id,node(id==='name-fix-row'?'hidden':''));
        return nodes.get(id);
    },addEventListener(){},createElement:()=>node(),createElementNS:()=>node()};
    const context={document,window:{addEventListener(){},scrollTo(){}},history:{replaceState(){},pushState(){}},
        location:{pathname:'/obs-menu'},performance:{now:()=>clock.now},setTimeout:()=>0,clearTimeout(){},setInterval:()=>0,
        fetch:(url,options={})=>{
            if(options&&options.method==='POST')requests.push({url,body:options.body});
            return new Promise(()=>{});
        },AbortController,AbortSignal,console,localStorage:storage};
    vm.runInNewContext(script+`\nglobalThis.menu={state,title,station,target,planName,stationZh,targetZh,visiblePlans,groups,groupPlans,standingSource,sharedSpawn,setDebug,renderSpawnImage,nameFixKey,autoPick,planUsage,manualStationDistance,maybeAutoSelect,stopAutoForManual,toggleAutoSelection,rememberSelection,restoreSelection,applyContext,applySelection,updateAutoButton,selectDefaultStationPoint,togglePreferredDefault,cycleStationPlan,loadPreferredStations,PREFERRED_STATION_KEY,SELECTION_KEY,MANUAL_MATCH_DISTANCE,MANUAL_HUD_HOLD_MS};`,context);
    return {context,menu:context.menu,nodes,requests,storage,clock,document};
};
const page=createPage();
const {state,title,station,target,planName,stationZh,targetZh,visiblePlans,groups,groupPlans,standingSource,sharedSpawn,setDebug,renderSpawnImage,nameFixKey,autoPick,planUsage,manualStationDistance,maybeAutoSelect,stopAutoForManual,toggleAutoSelection,rememberSelection,restoreSelection,applyContext,applySelection,updateAutoButton,selectDefaultStationPoint,togglePreferredDefault,cycleStationPlan,loadPreferredStations,PREFERRED_STATION_KEY,SELECTION_KEY,MANUAL_MATCH_DISTANCE,MANUAL_HUD_HOLD_MS} = page.menu;
const {requests,storage,clock}=page;
const plan = (id,name,map='de_mirage',team='T') => ({id,name,map,team});
const pin = (id,name,position,map='de_mirage',team='T') => ({...plan(id,name,map,team),anchor:{position,valid:true}});
const reset = (plans,_mode='station',group=null,selected=null) => {
    state.plans=plans;state.map='de_mirage';state.team='T';state.deadline=10000;
    state.mode='station';state.group=group;state.selected=selected;state.refs.clear();state.onlyCommon=true;
    state.plan=null;state.pending=null;state.autoSelect=true;state.autoHold=false;state.radar=null;
    state.stationRadar=null;state.heldItem='';state.inventory=[];state.roundPhase='';state.autoSwitchGeneration=null;
    state.cycleStationGeneration=null;state.preferredByStation={};state.stationCyclePick=null;
    state.lastAutoHud=null;state.lastAutoAt=0;requests.length=0;storage.clear();clock.now=100;
    updateAutoButton();
};
const hudEntries = () => requests.filter(item=>item.url==='/auto-hud.json').map(item=>JSON.parse(item.body));
const lastHud = () => {const values=hudEntries();return values.length?values[values.length-1]:null;};
const contextBody = overrides => ({valid:true,map:'de_mirage',team:'T',epoch:1,generation:1,remaining_ms:10000,
    round_phase:'live',inventory:['smoke'],held_item:{utility:'smoke'},...overrides});
const standing = (id,marker=false) => state.refs.set(id,{standing_ready:true,revision:id,
    ...(marker?{standing_marker:{x:.2,y:.4,label:'T2'}}:{})});
let failures=0,checks=0;
const check = (name,run) => {++checks;try{run();}catch(error){++failures;console.error('[失败] '+name+': '+error.message);}};

check('手动方案按当前位置计算站位距离',()=>{
    const p=pin('a','T家右楼梯 拱门内侧烟',[1422.938,-248.031]);
    reset([p]);
    state.radar={valid:true,x:1298,y:-356};
    assert.ok(manualStationDistance(p)>100);
    state.radar={valid:true,x:1422.9,y:-248.0};
    assert.ok(manualStationDistance(p)<1);
    state.radar.x=null;
    assert.equal(manualStationDistance(p),null);
});
check('自定义站位使用首个空白前的完整token',()=>{
    const p=plan('a','T垃圾桶左 快跳台烟 备用瞄角');
    assert.equal(station(p).key,'T垃圾桶左');assert.equal(station(p).label,'T垃圾桶左');
    assert.equal(target(p),'快跳台烟 备用瞄角');
});
check('已有地图前缀不进入站位名',()=>{
    for(const name of ['Mirage T垃圾桶左 快跳台烟','de_mirage T垃圾桶左 快跳台烟']){
        const p=plan('a',name);assert.equal(station(p).key,'T垃圾桶左');assert.equal(target(p),'快跳台烟');
    }
    assert.equal(target(plan('dust','Dust II T1 中门烟','de_dust2')),'中门烟');
});
check('无空白名称各自独立分组',()=>{
    assert.equal(station(plan('a','独立点位甲')).key,'独立点位甲');
    assert.equal(station(plan('b','独立点位乙')).key,'独立点位乙');
    assert.equal(target(plan('a','独立点位甲')),'独立点位甲');
});
check('按站位使用实际中文报点',()=>{
    const cases=[
        ['CT-A-Default Squeaky Smoke — From A Default','A默认'],
        ['CT-Box Start Molotov','CT箱'],
        ['CT-Heaven Squeaky Smoke — From Heaven','天堂'],
        ['CT-Outside-Main Silo HE','外场主'],
    ];
    for(const [name,label] of cases)assert.equal(stationZh({...plan('a',name,'de_nuke','CT'),name_zh:''}),label);
});
check('选择站位后默认选择第一个瞄点',()=>{
    const a=pin('a','T1 瞄点甲',[100,100]),b=pin('b','T1 瞄点乙',[100,100]);
    reset([b,a]);state.marks=new Map();state.mode='station';state.group=null;state.selected=null;state.plan=null;state.pending=null;
    const group=groups()[0];assert.equal(group.plans.length,2);
    state.group=group.key;
    const expected=groupPlans()[0].id;
    selectDefaultStationPoint();
    assert.equal(state.pending?.planId,expected);
    assert.equal(state.plan?.id,expected);
    const request=requests.find(item=>item.url==='/select.json');assert.ok(request);
    assert.equal(JSON.parse(request.body).plan_id,expected);
});
check('选择站位时不覆盖已有有效瞄点',()=>{
    const a=pin('a','T1 瞄点甲',[100,100]),b=pin('b','T1 瞄点乙',[100,100]);
    reset([b,a]);state.marks=new Map();state.mode='station';state.group=groups()[0].key;state.pending=null;
    state.selected=groupPlans()[0].id;
    selectDefaultStationPoint();
    assert.equal(state.pending,null);
});
check('按落点使用源中文名并本地化报点',()=>{
    const targetOf=(name,name_zh)=>targetZh({...plan('a',name,'de_nuke','CT'),name_zh});
    assert.equal(targetOf('CT-Box Start Molotov','Nuke Start 燃烧弹（CT Box 投）'),'T家 燃烧弹（CT箱 投）');
    assert.equal(targetOf('CT-Box T Outside Molotov','Nuke T Outside 开局燃烧弹（CT Box 投）'),'T外场 开局燃烧弹（CT箱 投）');
    assert.equal(targetOf('CT-A-Default Squeaky Smoke — From A Default','Nuke Squeaky 烟雾弹（A Default 投）（原地投）'),'吱吱 烟雾弹（A默认 投）（原地投）');
    assert.equal(targetOf('CT-Heaven Squeaky Smoke — From Heaven','Nuke Squeaky 烟雾弹（Heaven 投）（跳投）'),'吱吱 烟雾弹（天堂 投）（跳投）');
    assert.equal(targetOf('CT-Outside-Main Silo HE','Nuke Silo 手雷（Outside (Main) 投）'),'筒仓 手雷（外场主 投）');
});
check('其他地图按站位使用中文报点',()=>{
    const cases=[
        ['T-A-Short A Boost Smoke','de_dust2','T','A小'],
        ['T-Behind-T-Spawn Flash','de_dust2','T','T家后'],
        ['T-Close-Mid-Doors Molotov','de_dust2','T','中门近点'],
        ['T-Long-Blue Smoke','de_dust2','T','A大蓝箱'],
        ['T-Near-Taxi Flash','de_dust2','T','出租车旁'],
        ['T-Spawn-12 Smoke','de_dust2','T','T家12'],
        ['T-Spawn-S15 Smoke','de_dust2','T','T家S15'],
        ['T-Xbox Smoke','de_dust2','T','XBOX'],
        ['CT-B-Apartments Smoke','de_mirage','CT','B二楼'],
        ['T-Banana Molotov','de_inferno','T','香蕉道'],
        ['T-Heaven Smoke','de_ancient','T','天堂'],
        ['T-Temple Smoke','de_anubis','T','神庙'],
        ['T-Truck Smoke','de_cache','T','卡车'],
        ['T-Behind-Truck Smoke','de_nuke','T','车后'],
    ];
    for(const [name,map,team,label] of cases)
        assert.equal(stationZh({...plan('a',name,map,team),name_zh:''}),label,name);
});
check('其他地图按落点使用中文报点并去掉源地图前缀',()=>{
    const targetOf=(name,name_zh,map,team='T')=>targetZh({...plan('a',name,map,team),name_zh});
    assert.equal(targetOf('T-A-Short A Boost Smoke','Dust 2 A Boost 过点烟雾弹（A Short 投）','de_dust2'),'A高台 过点烟雾弹（A小 投）');
    assert.equal(targetOf('T-Lower-Tunnels B Smoke','Dust 2 B 绕后烟雾弹（Upper Tunnels 投）','de_dust2'),'B包 绕后烟雾弹（上B洞 投）');
    assert.equal(targetOf('T-Spawn-12 Long Cross Smoke','Dust 2 Long Block Cross 烟雾弹（T Spawn 投）','de_dust2'),'A大封烟过点 烟雾弹（T家 投）');
    assert.equal(targetOf('T-A-Short Catwalk Smoke','Dust 2 A Boost 过点烟雾弹（Catwalk 投）','de_dust2'),'A高台 过点烟雾弹（猫道 投）');
    assert.equal(targetOf('Mirage B Site Smoke','Mirage B Site 烟雾弹（B Apartments 投）','de_mirage'),'B包点 烟雾弹（B二楼 投）');
    assert.equal(targetOf('Inferno Banana Smoke','Inferno Banana 烟雾弹（T Spawn 投）','de_inferno'),'香蕉道 烟雾弹（T家 投）');
    assert.equal(targetOf('Ancient B Site Smoke','Ancient B Site 烟雾弹（B Long 投）','de_ancient'),'B包点 烟雾弹（B大 投）');
    assert.equal(targetOf('Anubis A Main Smoke','Anubis A Main 烟雾弹（T Spawn 10 投）','de_anubis'),'A主道 烟雾弹（T家10 投）');
    assert.equal(targetOf('Cache B Site Smoke','Cache B Site 烟雾弹（T Spawn S11 投）','de_cache'),'B包点 烟雾弹（T家S11 投）');
    assert.equal(targetOf('Nuke Outside Smoke','Nuke Outside 烟雾弹（T Roof 投）','de_nuke'),'外场 烟雾弹（屋顶 投）');
    assert.equal(targetOf('Nuke Main Smoke','Nuke Outside 近点 Main 烟雾弹（T Spawn 投）','de_nuke'),'外场 近点 主厅 烟雾弹（T家 投）');
});
check('编号站位兼容原T和CT来源前缀',()=>{
    assert.equal(station(plan('a','Mirage T1 VIP烟 R2')).key,'T1');
    assert.equal(station(plan('a','Mirage T1 VIP烟 R2')).number,1);
    assert.equal(target(plan('a','Mirage T1 VIP烟 R2')),'VIP烟');
    assert.equal(station(plan('b','CT来源3号 楼梯烟')).key,'CT3');
    assert.equal(target(plan('b','CT来源3号 楼梯烟')),'楼梯烟');
});
check('空白后的英文及中文落点完整保留',()=>{
    const p=plan('a','T垃圾桶左\tFast Platform under smoke 长名称备用角');
    assert.equal(station(p).key,'T垃圾桶左');assert.equal(target(p),'Fast Platform under smoke 长名称备用角');
});
check('自定义站位不混进同一个其他组',()=>{
    reset([plan('a','T垃圾桶左 快跳台烟'),plan('b','T垃圾桶左 拱门烟'),
        plan('c','T垃圾桶右 快跳台烟'),plan('d','独立点位甲'),plan('e','独立点位乙')]);
    const values=groups();assert.equal(values.length,4);
    assert.equal(values.find(item=>item.key==='T垃圾桶左').plans.length,2);
});
check('按站位按setpos拆分，不按名称合并',()=>{
    const a=pin('a','T-A-Short A Boost Smoke',[489.97,1943.97,96.03]);
    const b=pin('b','T-A-Short Goose Molotov',[273.32,1737.22,79.56]);
    const c=pin('c','T-A-Short A Short Smoke',[489.95,1943.97,96.03]);
    reset([a,b,c]);
    const values=groups();
    assert.equal(values.length,2);
    const merged=values.find(item=>item.key==='490.0,1944.0,96.0');
    assert.ok(merged);assert.equal(merged.plans.length,2);
    assert.equal(merged.coordinate,'489.97, 1943.97, 96.03');
    const goose=values.find(item=>item.key==='273.5,1737.0,79.5');
    assert.ok(goose);assert.equal(goose.plans.length,1);
    assert.equal(goose.coordinate,'273.32, 1737.22, 79.56');
    state.nameFixes=new Map([[nameFixKey('de_mirage','T','station','490.0,1944.0,96.0'),{label:'A小箱子里侧'}]]);
    assert.equal(groups().find(item=>item.key==='490.0,1944.0,96.0').label,'A小箱子里侧');
    state.nameFixes=new Map();
});
check('雷达站位映射自动选瞄点',()=>{
    const a=pin('a','T-A-Short A Boost Smoke',[489.97,1943.97,96.03]);a.usage_count_3m=1;
    const b=pin('b','T-A-Short A Short Smoke',[489.95,1943.97,96.03]);b.usage_count_3m=999;
    const mapping={maps:{de_mirage:{T:{plans:{
        a:{utility:'smoke',radar_x:100,radar_y:100,yaw:80},
        b:{utility:'smoke',radar_x:100,radar_y:100,yaw:10},
        c:{utility:'flash',radar_x:100,radar_y:100,yaw:10}
    }}}}};
    const radar={valid:true,radar_x:100,radar_y:100,yaw_game:10};
    assert.equal(autoPick(radar,'smoke',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick(radar,'flash',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick({...radar,radar_x:120},'smoke',[a,b],mapping,'de_mirage','T'),null);
    const world={valid:true,x:489.95,y:1943.97,yaw_game:10};
    assert.equal(autoPick(world,'smoke',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick({...world,x:1000},'smoke',[a,b],mapping,'de_mirage','T'),null);
    assert.equal(planUsage(a),1);assert.equal(planUsage(b),999);
});
check('自动推荐按背包道具过滤，不要求已经手持',()=>{
    const p=pin('s','A 烟',[100,100]);
    const mapping={maps:{de_mirage:{T:{plans:{s:{utility:'smoke',radar_x:100,radar_y:100,yaw:0}}}}}};
    const radar={valid:true,x:100,y:100,yaw_game:0};
    assert.equal(autoPick(radar,'smoke',[p],mapping,'de_mirage','T',200,['smoke','flash'],'live').id,'s');
    assert.equal(autoPick(radar,'flash',[p],mapping,'de_mirage','T',200,['smoke','flash'],'live').id,'s');
    assert.equal(autoPick(radar,'flash',[p],mapping,'de_mirage','T',200,['flash'],'live'),null);
    assert.equal(autoPick(radar,'',[p],mapping,'de_mirage','T',200,['smoke'],'live').id,'s');
});
check('旧走位范围失效，推荐和重复刷新仅展示站位，不触发精对',()=>{
    const spawn=pin('s','T1 VIP烟',[100,100,0]);spawn.spawn_slot=1;
    reset([spawn]);
    state.heldItem='flash';state.inventory=['smoke','flash'];
    state.radar={valid:true,x:100,y:100,yaw_game:0,spawn_slot:1,spawn_distance_units:0,spawn_margin_units:20};
    state.stationRadar={maps:{de_mirage:{T:{plans:{s:{utility:'smoke',radar_x:100,radar_y:100,yaw:0}}}}}};
    storage.setItem('xen.menu.autoWalkRange.v1','37');
    maybeAutoSelect();
    const hud=lastHud();assert.ok(hud);
    assert.equal(hud.plan_id,'s');assert.equal(hud.spawn,true);
    assert.ok(!('auto_walk_range' in hud));
    assert.ok(!html.includes('auto-walk-range'));
    for(const position of [120,108,105,100,100,100]){
        state.radar.x=position;clock.now+=125;maybeAutoSelect();
    }
    assert.ok(requests.every(request=>request.url!=='/align-grenade.json'));
});
check('自动推荐覆盖未进入雷达映射的目录方案',()=>{
    const p=pin('t','T右楼梯 跳台烟',[1422.97,-248.04,-104]);
    const mapping={maps:{de_mirage:{T:{plans:{}}}}};
    const radar={valid:true,x:1422.94,y:-248.03,yaw_game:200};
    assert.equal(autoPick(radar,'smoke',[p],mapping,'de_mirage','T',200,['smoke'],'live').id,'t');
    assert.equal(autoPick(radar,'flash',[p],mapping,'de_mirage','T',200,['flash'],'live'),null);
});
check('同站位微小坐标差合并且优先常用方案',()=>{
    const arch=pin('a','T右楼梯 拱门内侧烟',[1422.94,-248.03,-104]);
    const under=pin('b','T右楼梯 跳台下烟',[1422.97,-248.03,-104]);
    const platform=pin('c','T右楼梯 跳台烟',[1422.97,-248.04,-104]);platform.sybz=1;
    reset([arch,under,platform]);
    const values=groups();assert.equal(values.length,1);assert.equal(values[0].plans.length,3);
    state.group=values[0].key;assert.equal(groupPlans()[0].id,'c');
    state.selected=null;state.pending=null;state.plan=null;
    selectDefaultStationPoint();
    assert.equal(state.pending?.planId,'c');
    const radar={valid:true,x:1422.94,y:-248.03,yaw_game:-145.35};
    const mapping={maps:{de_mirage:{T:{plans:{}}}}};
    assert.equal(autoPick(radar,'smoke',[arch,under,platform],mapping,'de_mirage','T',200,['smoke'],'live').id,'c');
    assert.equal(autoPick({...radar,yaw_game:-155.37},'smoke',[arch,under,platform],mapping,'de_mirage','T',200,['smoke'],'live').id,'c');
});
check('T-Spawn名称方案只在实际出生点槽位开放，不依赖回合阶段',()=>{
    const s=pin('s','T-Spawn-S10 Top Mid Smoke',[100,100,0]);
    const mapping={maps:{de_mirage:{T:{plans:{s:{utility:'smoke',radar_x:100,radar_y:100}}}}}};
    const radar={valid:true,x:100,y:100,radar_x:100,radar_y:100,yaw_game:0,
        spawn_slot:10,spawn_distance_units:0,spawn_margin_units:20};
    assert.equal(autoPick(radar,'smoke',[s],mapping,'de_mirage','T',200,['smoke'],'freezetime').id,'s');
    for(const phase of ['live','warmup','over','unknown',''])
        assert.equal(autoPick(radar,'smoke',[s],mapping,'de_mirage','T',200,['smoke'],phase).id,'s',phase);
    assert.equal(autoPick({...radar,spawn_slot:9},'smoke',[s],mapping,'de_mirage','T',200,['smoke'],'freezetime'),null);
    assert.equal(autoPick({...radar,spawn_distance_units:50},'smoke',[s],mapping,'de_mirage','T',200,['smoke'],'freezetime'),null);
});
check('按站位不能拿另一自定义站位图片',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T垃圾桶右 拱门烟');
    reset([a,b],'station',station(a).key,'a');standing('b');assert.equal(standingSource(),null);
});
check('道具助手已移除按落点入口',()=>{
    assert.equal(html.includes('by-target'),false);
    assert.equal(html.includes('按落点'),false);
});
check('原Mirage T1到T5带编号共图仍可复用',()=>{
    const a=plan('a','T1 VIP烟'),b=plan('b','T2 过点烟');
    reset([a,b],'station','T1','a');standing('b',true);assert.equal(standingSource().id,'b');
    assert.equal(sharedSpawn(a),true);
});
check('普通站位和CT不能误入Mirage T出生点共图',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T2 过点烟');
    reset([a,b],'station',station(a).key,'a');standing('b',true);assert.equal(standingSource(),null);
    state.team='CT';assert.equal(sharedSpawn(b),false);
});
check('调试菜单可独立开关且不改变主推荐模式',()=>{
    reset([plan('a','Mirage T1 VIP烟 R2')],'station','T1','a');
    const mode=state.mode,group=state.group;
    assert.equal(state.debugOpen,false);
    setDebug(true);assert.equal(state.debugOpen,true);
    setDebug(false);assert.equal(state.debugOpen,false);
    assert.equal(state.mode,mode);assert.equal(state.group,group);
});
check('Dust2出生点总图使用通用地图和阵营接口',()=>{
    state.map='de_dust2';state.team='T';state.group='T11';state.spawnImageFailed='';
    assert.equal(renderSpawnImage(node(),'T11'),true);
});
check('带 Spawn 编号的站位优先现行总图，缺图只回退本方案独立截图',()=>{
    const p=pin('dust','T-Spawn-12 Mid Doors Smoke',[-493,-808,108.56],'de_dust2');
    reset([p]);state.map=p.map;state.group=groups()[0].key;state.selected=p.id;state.spawnImageFailed='';
    const container=page.document.getElementById('standing');
    state.refs.set(p.id,{revision:'test',standing_ready:true,shared_spawn:false});
    page.context.renderImages();
    assert.equal(container.children[0].src,'/spawn-image.jpg?map=de_dust2&team=T');
    container.children[0].onerror();
    assert.equal(container.children[0].src,'/reference/standing.png?plan_id=dust&revision=test');
    state.refs.get(p.id).shared_spawn=true;
    page.context.renderImages();
    assert.ok(container.innerHTML.includes('尚未导入'));
});
check('道具名称优先使用 json 中文 name',()=>{
    assert.equal(planName({...plan('a','Mirage T1 VIP烟'),name_zh:'Mirage A 默认烟'}),'Mirage A 默认烟');
    assert.equal(planName(plan('b','Mirage T2 过点烟')),'Mirage T2 过点烟');
});
check('默认隐藏 sybz=0，保留 sybz=1 与无字段现役方案',()=>{
    const a={...plan('a','Mirage T1 VIP烟'),sybz:1};
    const b={...plan('b','Mirage T2 过点烟'),sybz:0};
    const c=plan('c','Mirage T3 烟');
    reset([a,b,c]);
    assert.equal(state.onlyCommon,true);
    assert.deepEqual(visiblePlans().map(item=>item.id).sort(),['a','c']);
    state.onlyCommon=false;
    assert.equal(visiblePlans().length,3);
});
check('页面提供保留/移除/投掷不准确标记入口',()=>{
    for(const text of ['id="mark-bar"','data-mark="keep"','data-mark="remove"','data-mark="inaccurate"',
        '/marks.json','保留','移除','投掷不准确'])assert.ok(html.includes(text));
});
check('页面提供不采集的一键传送入口',()=>{
    assert.ok(html.includes('id="teleport-only"'));
    assert.ok(html.includes('一键传送</button>'));
});
check('验证页可记录中文名纠错并覆盖分组名',()=>{
    assert.ok(html.includes('id="name-fix-open"'));
    assert.ok(html.includes('id="name-fix-input"'));
    reset([plan('a','T垃圾桶左 快跳台烟'),plan('b','T垃圾桶右 拱门烟')]);
    state.nameFixes = new Map([[nameFixKey('de_mirage','T','station','T垃圾桶左'),{label:'测试纠错名'}]]);
    assert.equal(groups().find(group=>group.key==='T垃圾桶左').label,'测试纠错名');
    state.nameFixes = new Map();
});
check('手动选中方案后自动关闭时不被自动推荐覆盖',()=>{
    const manual=pin('m','T1 手动烟',[100,100]);manual.spawn_slot=1;
    const auto=pin('a','T2 自动烟',[500,500]);
    reset([manual,auto],'station','T1','m');
    state.plan=manual;state.autoSelect=false;state.autoHold=true;state.roundPhase='live';
    state.heldItem='smoke';state.inventory=['smoke'];
    state.radar={valid:true,x:102,y:100,radar_x:102,radar_y:100,yaw_game:0};
    state.stationRadar={maps:{de_mirage:{T:{plans:{
        m:{utility:'smoke',radar_x:102,radar_y:100,yaw:0},
        a:{utility:'smoke',radar_x:102,radar_y:100,yaw:0}}}}}};
    maybeAutoSelect();
    const hud=lastHud();
    assert.equal(hud.plan_id,'m');assert.equal(hud.reason,'手动选择');
    assert.equal(hud.position_matched,true);assert.ok(Math.abs(hud.position_distance-2)<1e-9);
    assert.equal(state.autoSelect,false);assert.equal(state.plan.id,'m');
    assert.equal(requests.some(item=>item.url==='/select.json'),false);
});
check('解冻后冻结确认撤销，高置信实测候选不能标为已确认',()=>{
    const p=createPage();
    p.menu.applyContext(contextBody({round_phase:'live'}),p.clock.now);
    p.document.getElementById('rv-canvas').getContext=()=>({});
    p.context.Image=class {};
    vm.runInNewContext("renderRadar({map:'de_mirage',team:'T',valid:true,confidence:'high',spawn_slot:6,freeze_spawn:{slot:0}})",p.context);
    const badge=p.nodes.get('radar-badge').textContent;
    assert.ok(!badge.includes('已确认'),badge);
    assert.ok(badge.includes('候选'),badge);
    assert.equal(vm.runInNewContext("refreshInterval()",p.context),500);
    p.menu.state.roundPhase='freezetime';
    assert.equal(vm.runInNewContext("refreshInterval()",p.context),125);
    p.menu.state.radar.freeze_spawn={slot:6,x:1216,y:-307};
    assert.equal(vm.runInNewContext("refreshInterval()",p.context),500);
});
check('确认后买入即推荐，解冻遮挡和实测偏差不要求微调，离位立即撤销',()=>{
    const s=pin('fixed','T6 VIP烟',[1216,-307,0]);
    reset([s]);
    applyContext(contextBody({round_phase:'freezetime',inventory:[]}),clock.now);
    state.stationRadar={maps:{de_mirage:{T:{plans:{fixed:{utility:'smoke'}}}}}};
    state.radar={map:'de_mirage',team:'T',valid:false,age_ms:1500,freeze_spawn:{slot:6,x:1216,y:-307,generation:'89'}};
    maybeAutoSelect();
    assert.equal(lastHud().matched,false);
    applyContext(contextBody({round_phase:'freezetime',held_item:{utility:'flash'}}),clock.now);
    assert.equal(lastHud().plan_id,'fixed');
    assert.equal(lastHud().confirmed_spawn,'T6');
    assert.equal(lastHud().position_matched,true);
    assert.equal(lastHud().position_pending,false);
    assert.equal(lastHud().spawn_generation,'89');
    assert.equal(lastHud().position_distance,null);
    state.radar={...state.radar,valid:true,x:1224,y:-307,spawn_slot:5};
    applyContext(contextBody({round_phase:'live'}),clock.now);
    assert.equal(lastHud().confirmed_spawn,'T6');
    assert.equal(lastHud().position_distance,null);
    state.radar.freeze_spawn={slot:0};
    maybeAutoSelect();
    assert.equal(lastHud().matched,false);
    assert.ok(!lastHud().confirmed_spawn);
});
check('手动选择的固定方案不依赖站位映射或距离，换号、离位和回合切换后不沿用确认',()=>{
    const s=pin('manual','CT-Spawn-5 快烟',[-1776,-1976,-264],'de_mirage','CT');
    const other=pin('other','CT4 快烟',[-1656,-1976,-267],'de_mirage','CT');
    reset([s,other]);
    applyContext(contextBody({team:'CT',round_phase:'live'}),clock.now);
    state.autoSelect=false;state.selected='manual';state.group=groups().find(group=>group.plans[0]===s).key;
    state.radar={map:'de_mirage',team:'CT',valid:false,freeze_spawn:{slot:5,x:-1776,y:-1976,generation:'94'}};
    maybeAutoSelect();
    assert.equal(lastHud().confirmed_spawn,'CT5');assert.equal(lastHud().position_matched,true);
    assert.equal(lastHud().position_distance,null);assert.equal(lastHud().auto_selected,false);
    assert.equal(lastHud().spawn_generation,'94');
    state.selected='other';state.group=groups().find(group=>group.plans[0]===other).key;
    state.radar={...state.radar,valid:true,x:-1656,y:-1976};
    maybeAutoSelect();
    assert.ok(!lastHud().confirmed_spawn);assert.equal(lastHud().position_matched,false);
    state.selected='manual';state.group=groups().find(group=>group.plans[0]===s).key;
    maybeAutoSelect();assert.equal(lastHud().confirmed_spawn,'CT5');
    applyContext(contextBody({team:'CT',round_phase:'freezetime'}),clock.now);
    assert.ok(!lastHud().confirmed_spawn);assert.equal(lastHud().position_matched,false);
    assert.equal(requests.filter(r=>r.url==='/select.json').length,0);
});
check('非数值和低质量位置不能冒充普通站位的零距离',()=>{
    const p=pin('axis','A 烟',[0,100,0]);
    const map={maps:{de_mirage:{T:{plans:{axis:{utility:'smoke',radar_x:10,radar_y:20}}}}}};
    const at=(r)=>autoPick(r,'smoke',[p],map,'de_mirage','T',200,['smoke'],'live');
    const base={valid:true,x:0,y:100,radar_x:10,radar_y:20};
    assert.equal(at(base).id,p.id);
    for(const x of [null,false,'','0',NaN,Infinity,undefined]){
        assert.equal(at({...base,x}),null,'异常坐标不得按零或像素回退 '+String(x));
    }
    assert.equal(at({...base,refined:false}),null);
    for(const distance_units of [null,false,'',-1,NaN,Infinity]){
        assert.equal(at({valid:true,x:500,y:500,nearby:[
            {source:'plan',plan_id:p.id,utility_type:'smoke',distance_units}
        ]}),null);
    }
    assert.equal(at({valid:true,radar_x:10,radar_y:20}).id,p.id);
    map.maps.de_mirage.T.plans.axis.radar_x=1;
    assert.equal(at({valid:true,radar_x:null,radar_y:20}),null);
});
check('普通站位的 5u 边界保持，手选不把空坐标当成零',()=>{
    const p=pin('axis','A 烟',[0,100,0]);
    for(const auto of [true,false]){
        for(const x of [null,5,5.01]){
            const fresh=createPage();
            const {state,applyContext,maybeAutoSelect}=fresh.menu;
            state.plans=[p];applyContext(contextBody({round_phase:'live'}),100);
            state.autoSelect=auto;state.selected=p.id;state.inventory=['smoke'];
            state.group=fresh.menu.groups()[0].key;
            assert.equal(fresh.menu.groupPlans()[0]?.id,p.id);
            state.stationRadar={maps:{de_mirage:{T:{plans:{axis:{utility:'smoke'}}}}}};
            state.radar={valid:true,map:'de_mirage',team:'T',x,y:100};
            maybeAutoSelect();
            const hud=JSON.parse(fresh.requests.filter(q=>q.url==='/auto-hud.json').at(-1).body);
            assert.equal(hud.position_matched,x===5,'自动='+auto+' 坐标='+x);
            if(!auto&&x===5){
                state.radar.x=null;maybeAutoSelect();
                const invalid=JSON.parse(fresh.requests.filter(q=>q.url==='/auto-hud.json').at(-1).body);
                assert.equal(invalid.position_matched,false,'明确畸形的坐标不得使用手选缓存');
            }
        }
    }
});
check('带出生区地名的普通站位按距离推荐，保留 5u 匹配要求',()=>{
    const s=pin('normal','T-Spawn Mid Flash',[-736,-1901,-153],'de_ancient','T');
    reset([s]);state.map='de_ancient';state.inventory=['flash'];state.roundPhase='live';
    state.stationRadar={maps:{de_ancient:{T:{plans:{normal:{utility:'flash'}}}}}};
    state.radar={map:'de_ancient',team:'T',valid:true,x:-742,y:-1901,freeze_spawn:{slot:0}};
    maybeAutoSelect();
    assert.equal(lastHud().plan_id,'normal');assert.equal(lastHud().spawn,false);
    assert.equal(lastHud().position_matched,false);assert.equal(lastHud().position_distance,6);
});
check('确认后按固定号位推荐，实测距离、白尖与相邻号位不覆盖确认',()=>{
    const s=pin('s','T2 VIP烟',[1216,-307,0]);
    const other=pin('o','T1 VIP烟',[1296,-352,0]);
    const normal=pin('n','楼梯 跳台烟',[1280,-300,0]);
    const misplaced=pin('f','T2 偏远烟',[1000,-300,0]);
    const plans=[s,other,normal,misplaced];
    reset(plans);
    state.stationRadar={maps:{de_mirage:{T:{plans:Object.fromEntries(plans.map(p=>[p.id,{utility:'smoke'}]))}}}};
    state.roundPhase='freezetime';state.inventory=['smoke'];
    state.radar={map:'de_mirage',team:'T',valid:false,age_ms:30,freeze_spawn:{slot:2,x:1216,y:-307}};
    maybeAutoSelect();
    const hud=lastHud();
    assert.equal(hud.plan_id,'s');assert.equal(hud.spawn,true);
    assert.equal(hud.position_matched,true);
    assert.equal(hud.confirmed_spawn,'T2');assert.equal(hud.position_distance,null);
    assert.equal(hud.station_plan_count,1);assert.equal(hud.position_pending,false);
    assert.ok(requests.some(r=>r.url==='/select.json'));
    const pick=(r,inventory=['smoke'],phase='freezetime')=>autoPick(r,'',plans,state.stationRadar,'de_mirage','T',200,inventory,phase);
    assert.equal(pick(state.radar,[]),null);
    assert.equal(pick(state.radar,['smoke'],'live').id,'s');
    assert.equal(pick(state.radar,['smoke'],'over'),null);
    assert.equal(pick({...state.radar,team:'CT'}),null);
    assert.equal(pick({...state.radar,map:'de_nuke'}),null);
    const current={...state.radar,valid:true,refined:true,x:1216,y:-301,spawn_slot:2,spawn_distance_units:6,spawn_margin_units:70};
    state.radar=current;maybeAutoSelect();
    assert.equal(lastHud().position_matched,true);assert.equal(lastHud().position_distance,null);
    assert.equal(lastHud().position_pending,false);
    assert.equal(pick({...current,age_ms:501}).id,'s');
    // 方案在本号位的独占区域内，录入坐标与出生表的差值不套普通站位 5u。
    assert.equal(pick({...current,freeze_spawn:{slot:2,x:1223,y:-307,binding_radius:44}})?.id,'s');
    assert.equal(pick({...current,freeze_spawn:{slot:2,x:NaN,y:-307}}),null);
    assert.equal(pick({...current,team:'CT'}),null);
    assert.equal(pick({...current,freeze_spawn:{slot:2,x:1250,y:-307}})?.id,'n');
    state.radar={...current,y:-304,spawn_distance_units:3};maybeAutoSelect();
    assert.equal(lastHud().position_matched,true);
    assert.equal(pick({...current,freeze_spawn:{slot:0}}),null);
    assert.equal(pick({...current,spawn_slot:1,x:1296,y:-352}).id,'s');
    assert.equal(pick({...current,spawn_slot:1,x:1296,y:-352},['smoke'],'live').id,'s');
    assert.equal(pick({...current,spawn_slot:1,x:1296,y:-352,freeze_spawn:{slot:0}},['smoke'],'live').id,'n');
    assert.equal(pick({...current,spawn_slot:1,x:1296,y:-352,freeze_spawn:undefined},['smoke'],'live').id,'o');
});
check('已确认号位缺少本槽方案时保留正常附近点，冲突和跨回合旧帧不选点',()=>{
    const normal=pin('n','楼梯 跳台烟',[1280,-300,0]);
    reset([normal]);
    state.stationRadar={maps:{de_mirage:{T:{plans:{n:{utility:'smoke'}}}}}};
    state.inventory=['smoke'];state.roundPhase='over';
    state.radar={map:'de_mirage',team:'T',valid:true,refined:true,x:1216,y:-307,age_ms:20,
        spawn_slot:2,spawn_distance_units:1,spawn_margin_units:80,freeze_spawn:{slot:2,x:1216,y:-307}};
    maybeAutoSelect();
    assert.equal(lastHud().matched,false);
    state.roundPhase='freezetime';maybeAutoSelect();
    assert.equal(lastHud().plan_id,'n');assert.equal(lastHud().spawn,false);
    assert.equal(lastHud().position_matched,false);assert.ok(lastHud().position_distance>5);
    state.roundPhase='live';maybeAutoSelect();
    assert.equal(lastHud().plan_id,'n');assert.ok(!lastHud().confirmed_spawn);
    state.roundPhase='freezetime';
    state.radar.freeze_spawn={slot:0};maybeAutoSelect();
    assert.equal(lastHud().matched,false);
    assert.equal(lastHud().position_matched,false);
});
check('自动推荐只在对应固定出生点槽位开放出生点方案，不依赖回合阶段',()=>{
    const spawn=plan('s','T1 快烟');spawn.spawn_slot=1;
    const mapping={maps:{de_mirage:{T:{plans:{
        s:{utility:'smoke',radar_x:100,radar_y:100,yaw:0,spawn_slot:1},
        }}}}};
    const radar={valid:true,radar_x:100,radar_y:100,yaw_game:0,spawn_slot:1,
        spawn_distance_units:0,spawn_margin_units:20};
    assert.equal(autoPick(radar,'smoke',[spawn],mapping,'de_mirage','T',200,null,'freezetime').id,'s');
    for(const phase of ['live','warmup','over','unknown',''])
        assert.equal(autoPick(radar,'smoke',[spawn],mapping,'de_mirage','T',200,null,phase).id,'s',phase);
    const far={...radar,spawn_distance_units:50,spawn_margin_units:20};
    assert.equal(autoPick(far,'smoke',[spawn],mapping,'de_mirage','T',200,null,'freezetime'),null);
    const otherSlot={...radar,spawn_slot:2};
    assert.equal(autoPick(otherSlot,'smoke',[spawn],mapping,'de_mirage','T',200,null,'freezetime'),null);
});
check('附近道具列表同样只在实际出生点槽位开放出生点方案',()=>{
    const spawn=plan('s','T1 快烟');spawn.spawn_slot=1;
    const normal=plan('n','中门烟');
    const mapping={maps:{de_mirage:{T:{plans:{}}}}};
    const nearby=item=>({source:'plan',plan_id:item.id,spawn_slot:item.spawn_slot||0,
        distance_units:5,utility_type:'smoke',name:item.name});
    const radar={valid:true,radar_x:100,radar_y:100,yaw_game:0,spawn_slot:1,
        spawn_distance_units:0,spawn_margin_units:20,nearby:[nearby(spawn)]};
    assert.equal(autoPick(radar,'smoke',[spawn],mapping,'de_mirage','T',200,['smoke'],'freezetime').id,'s');
    for(const phase of ['live','warmup','over','unknown',''])
        assert.equal(autoPick(radar,'smoke',[spawn],mapping,'de_mirage','T',200,['smoke'],phase).id,'s',phase);
    const liveRadar={...radar,nearby:[nearby(normal)]};
    assert.equal(autoPick(liveRadar,'smoke',[normal],mapping,'de_mirage','T',200,['smoke'],'live').id,'n');
});
check('页面保存round_phase，出生点推荐由实际出生点槽位决定',()=>{
    const spawn=plan('s','T1 快烟');spawn.spawn_slot=1;
    reset([spawn],'station','T1',null);
    state.heldItem='smoke';state.inventory=['smoke'];
    state.radar={valid:true,radar_x:100,radar_y:100,yaw_game:0,spawn_slot:1,
        spawn_distance_units:0,spawn_margin_units:20};
    state.stationRadar={maps:{de_mirage:{T:{plans:{
        s:{utility:'smoke',radar_x:100,radar_y:100,yaw:0,spawn_slot:1}}}}}};
    applyContext(contextBody({round_phase:'live'}),clock.now);
    assert.equal(state.roundPhase,'live');
    assert.equal(lastHud()?.plan_id,'s');assert.equal(lastHud().auto_selected,true);
    applyContext(contextBody({round_phase:'freezetime'}),clock.now);
    assert.equal(state.roundPhase,'freezetime');
    const hud=lastHud();
    assert.ok(hud);assert.equal(hud.plan_id,'s');assert.equal(hud.auto_selected,true);
});
check('手动状态写入localStorage并在页面重载后恢复',()=>{
    const manual=pin('m','T1 手动烟',[100,100]),other=pin('a','T2 自动烟',[500,500]);
    reset([manual,other],'station','T1','m');
    state.plan=manual;state.autoSelect=true;state.autoHold=false;
    stopAutoForManual();
    assert.equal(state.autoSelect,false);assert.equal(state.autoHold,true);
    let stored=JSON.parse(storage.getItem(SELECTION_KEY));
    assert.equal(stored.plan,'m');assert.equal(stored.autoSelect,false);assert.equal(stored.autoHold,true);
    const reloaded=createPage(storage),s=reloaded.menu.state;
    s.plans=[manual,other];s.map='de_mirage';s.team='T';s.deadline=10000;s.mode='station';
    s.group=null;s.selected=null;s.autoSelect=true;s.autoHold=false;reloaded.menu.updateAutoButton();
    assert.equal(reloaded.menu.restoreSelection(),true);
    assert.equal(s.group,'T1');assert.equal(s.plan?.id,'m');assert.equal(s.selected,null);
    assert.equal(s.autoSelect,false);assert.equal(s.autoHold,true);
    const button=reloaded.context.document.getElementById('auto-select');
    assert.equal(button.classList.contains('active'),false);
    assert.equal(button.getAttribute('aria-pressed'),'false');
    assert.equal(JSON.parse(reloaded.storage.getItem(SELECTION_KEY)).autoSelect,false);
});
check('旧选择记录缺少自动开关时按自动开启兼容',()=>{
    const manual=pin('m','T1 手动烟',[100,100]);
    reset([manual],'station','T1','m');
    storage.setItem(SELECTION_KEY,JSON.stringify({map:'de_mirage',team:'T',mode:'station',group:'T1',plan:'m'}));
    state.group=null;state.selected=null;state.autoSelect=false;state.autoHold=true;updateAutoButton();
    assert.equal(restoreSelection(),true);
    assert.equal(state.plan?.id,'m');assert.equal(state.selected,null);assert.equal(state.autoSelect,true);assert.equal(state.autoHold,false);
    const button=page.context.document.getElementById('auto-select');
    assert.equal(button.classList.contains('active'),true);
    assert.equal(button.getAttribute('aria-pressed'),'true');
    const stored=JSON.parse(storage.getItem(SELECTION_KEY));
    assert.equal(stored.autoSelect,true);assert.equal(stored.autoHold,false);
});
check('地图、阵营或模式不匹配的记录不恢复自动开关',()=>{
    const manual=pin('m','T1 手动烟',[100,100]);
    const record=overrides=>JSON.stringify({map:'de_mirage',team:'T',mode:'station',group:'T1',plan:'m',
        autoSelect:true,autoHold:false,...overrides});
    reset([manual],'station',null,null);
    state.autoSelect=false;state.autoHold=true;
    for(const value of [record({map:'de_dust2'}),record({team:'CT'}),record({mode:'other'}),record({mode:'target'})]){
        storage.setItem(SELECTION_KEY,value);
        assert.equal(restoreSelection(),false);
        assert.equal(state.autoSelect,false);assert.equal(state.autoHold,true);
    }
});
check('#auto-select开关切换持久化自动状态',()=>{
    const manual=pin('m','T1 手动烟',[100,100]);
    reset([manual],'station','T1','m');state.plan=manual;
    toggleAutoSelection();
    assert.equal(state.autoSelect,false);assert.equal(state.autoHold,false);
    let stored=JSON.parse(storage.getItem(SELECTION_KEY));
    assert.equal(stored.autoSelect,false);assert.equal(stored.autoHold,false);
    assert.equal(page.context.document.getElementById('auto-select').classList.contains('active'),false);
    toggleAutoSelection();
    assert.equal(state.autoSelect,true);assert.equal(state.autoHold,false);
    stored=JSON.parse(storage.getItem(SELECTION_KEY));
    assert.equal(stored.autoSelect,true);assert.equal(stored.autoHold,false);
    assert.equal(page.context.document.getElementById('auto-select').classList.contains('active'),true);
});
check('雷达短暂失效时手动HUD保持上次有效匹配，超过保持期诚实发布',()=>{
    const manual=pin('m','T1 手动烟',[100,100]);
    reset([manual],'station','T1','m');
    state.plan=manual;state.autoSelect=false;state.autoHold=true;state.roundPhase='live';
    state.heldItem='smoke';state.inventory=['smoke'];
    state.stationRadar={maps:{de_mirage:{T:{plans:{m:{utility:'smoke'}}}}}};
    state.radar={valid:true,x:102,y:100,radar_x:102,radar_y:100,yaw_game:0};
    maybeAutoSelect();
    const initial=lastHud();
    assert.equal(initial.matched,true);assert.equal(initial.position_matched,true);
    assert.ok(Math.abs(initial.position_distance-2)<1e-9);
    clock.now+=400;requests.length=0;
    state.radar={valid:false,reason:'雷达短暂失效'};state.heldItem='flash';
    maybeAutoSelect();
    const sticky=lastHud();
    assert.equal(sticky.matched,true);assert.equal(sticky.plan_id,'m');
    assert.equal(sticky.position_matched,true);assert.ok(Math.abs(sticky.position_distance-2)<1e-9);
    assert.equal(sticky.held,'闪光弹');
    assert.ok(!hudEntries().some(item=>item.matched===true&&item.position_matched===false&&item.position_distance===0));
    clock.now+=MANUAL_HUD_HOLD_MS;requests.length=0;
    maybeAutoSelect();
    const honest=lastHud();
    assert.equal(honest.matched,false);assert.equal(honest.selected,true);assert.equal(honest.plan_id,'m');
    assert.ok(honest.reason.includes('雷达不可用'));
    assert.ok(!hudEntries().some(item=>item.matched===true&&item.position_matched===false&&item.position_distance===0));
});
check('auto_switch_generation变化时从手动切回自动并覆盖手动方案',()=>{
    const manual=pin('m','T垃圾桶左 手动烟',[10,10]),auto=pin('a','T垃圾桶右 自动烟',[100,100]);
    reset([manual,auto],'station','T1','m');
    state.plan=manual;state.autoSelect=false;state.autoHold=true;state.heldItem='smoke';state.inventory=['smoke'];
    state.stationRadar={maps:{de_mirage:{T:{plans:{
        m:{utility:'smoke',radar_x:10,radar_y:10,yaw:0},
        a:{utility:'smoke',radar_x:100,radar_y:100,yaw:0}}}}}};
    state.radar={valid:true,radar_x:100,radar_y:100,yaw_game:0};
    rememberSelection();
    applyContext(contextBody({auto_switch_generation:3}),clock.now);
    assert.equal(state.autoSelect,false);assert.equal(state.autoHold,true);assert.equal(state.selected,'m');
    assert.equal(state.roundPhase,'live');
    applyContext(contextBody({auto_switch_generation:3}),clock.now);
    assert.equal(state.autoSelect,false);
    requests.length=0;
    applyContext(contextBody({auto_switch_generation:4}),clock.now);
    assert.equal(state.autoSelect,true);assert.equal(state.autoHold,false);
    const button=page.context.document.getElementById('auto-select');
    assert.equal(button.classList.contains('active'),true);
    assert.equal(JSON.parse(storage.getItem(SELECTION_KEY)).autoSelect,true);
    const hud=lastHud();
    assert.ok(hud);assert.equal(hud.plan_id,'a');assert.equal(hud.auto_selected,true);
    assert.ok(requests.some(item=>item.url==='/select.json'&&JSON.parse(item.body).plan_id==='a'));
    const pendingId=state.pending?.requestId;
    applySelection({generation:state.serviceGeneration,request_id:pendingId,state:'selected',plan_id:'a',
        actual_plan_id:'a',guidance:{state:'hidden',plan_id:'',message:''}});
    assert.equal(state.selected,'a');
    const stored=JSON.parse(storage.getItem(SELECTION_KEY));
    assert.equal(stored.plan,'a');assert.equal(stored.autoSelect,true);
});
check('auto_switch_generation初始0不触发自动切换',()=>{
    const manual=pin('m','T1 手动烟',[10,10]);
    reset([manual],'station','T1','m');
    state.plan=manual;state.autoSelect=false;state.autoHold=true;
    applyContext(contextBody({auto_switch_generation:0}),clock.now);
    assert.equal(state.autoSelect,false);assert.equal(state.autoHold,true);
    applyContext(contextBody({auto_switch_generation:0}),clock.now);
    assert.equal(state.autoSelect,false);assert.equal(state.autoHold,true);
});
check('同站位多点位支持界面设为默认推荐并跨重载生效',()=>{
    const a={...pin('a','T右楼梯 拱门烟',[1423,-248,-104]),sybz:1,usage_count_total:100,anchor:{position:[1423,-248,-104],angles:[-39.8,-145.3,0],valid:true}};
    const b={...pin('b','T右楼梯 警家烟',[1423,-248,-104]),sybz:1,usage_count_total:10,anchor:{position:[1423,-248,-104],angles:[-22.5,-130.0,0],valid:true}};
    reset([a,b]);
    state.group=groups()[0].key;state.selected='b';state.plan=b;
    state.heldItem='smoke';state.inventory=['smoke'];
    state.stationRadar={maps:{de_mirage:{T:{plans:{a:{utility:'smoke',yaw:-145.3},b:{utility:'smoke',yaw:-130.0}}}}}};
    state.radar={valid:true,x:1423,y:-248,yaw_game:-145.3};
    // 未设默认前，朝向与使用量均偏向 a
    assert.equal(autoPick(state.radar,'smoke',visiblePlans(),state.stationRadar,'de_mirage','T',200,['smoke'],'live')?.id,'a');
    // 设为默认推荐 b，持久化并优先推荐 b
    togglePreferredDefault();
    assert.ok(storage.getItem(PREFERRED_STATION_KEY));
    const picked=autoPick(state.radar,'smoke',visiblePlans(),state.stationRadar,'de_mirage','T',200,['smoke'],'live');
    assert.equal(picked?.id,'b');
    assert.equal(picked?._stationPlanCount,2);
    assert.equal(picked?._stationPlanIndex,1);
    // 重载页面后仍保持默认推荐 b
    const reloaded=createPage(storage);
    reloaded.menu.state.plans=[a,b];reloaded.menu.state.map='de_mirage';reloaded.menu.state.team='T';reloaded.menu.state.deadline=10000;
    reloaded.menu.state.stationRadar=state.stationRadar;reloaded.menu.state.radar=state.radar;
    assert.equal(reloaded.menu.autoPick(state.radar,'smoke',reloaded.menu.visiblePlans(),state.stationRadar,'de_mirage','T',200,['smoke'],'live')?.id,'b');
});
check('cycle_station_generation 递增时循环切换同站位点位，仅输出序号和推荐',()=>{
    const a={...pin('a','T右楼梯 拱门烟',[1423,-248,-104]),sybz:1,usage_count_total:100,anchor:{position:[1423,-248,-104],angles:[-39.8,-145.3,0],valid:true}};
    const b={...pin('b','T右楼梯 警家烟',[1423,-248,-104]),sybz:1,usage_count_total:50,anchor:{position:[1423,-248,-104],angles:[-22.5,-130.0,0],valid:true}};
    const c={...pin('c','T右楼梯 跳台烟',[1423,-248,-104]),sybz:1,usage_count_total:10,anchor:{position:[1423,-248,-104],angles:[-15.0,-118.0,0],valid:true}};
    reset([a,b,c]);
    state.heldItem='smoke';state.inventory=['smoke'];
    state.stationRadar={maps:{de_mirage:{T:{plans:{
        a:{utility:'smoke',yaw:-145.3},b:{utility:'smoke',yaw:-130.0},c:{utility:'smoke',yaw:-118.0}}}}}};
    state.radar={valid:true,x:1423,y:-248,yaw_game:-145.3};
    applyContext(contextBody({cycle_station_generation:1}),clock.now);
    let hud=lastHud();
    assert.equal(hud.plan_id,'a');
    assert.equal(hud.station_plan_index,1);
    assert.equal(hud.station_plan_count,3);
    for(const field of ['has_target_angles','target_yaw','target_pitch'])assert.ok(!(field in hud));
    // 模拟已加载完成 a，再按方向键右切到 b
    state.pending=null;state.selected='a';
    applyContext(contextBody({cycle_station_generation:2}),clock.now);
    hud=lastHud();
    assert.equal(hud.plan_id,'b');
    assert.equal(hud.station_plan_index,2);
    assert.equal(hud.station_plan_count,3);
    // 再按一次切到 c
    state.pending=null;state.selected='b';
    applyContext(contextBody({cycle_station_generation:3}),clock.now);
    hud=lastHud();
    assert.equal(hud.plan_id,'c');
    assert.equal(hud.station_plan_index,3);
    // 再按一次回到 a
    state.pending=null;state.selected='c';
    applyContext(contextBody({cycle_station_generation:4}),clock.now);
    hud=lastHud();
    assert.equal(hud.plan_id,'a');
    assert.equal(hud.station_plan_index,1);
});
check('同出生号位多道具坐标存在1.6u微小偏移时仍合并推荐并支持循环切换',()=>{
    const elbow={...pin('elbow','CT-Spawn-3 Elbow Smoke',[-352.49,1726.20,28.69],'de_ancient','CT'),sybz:1,usage_count_3m:564};
    const bdoors={...pin('bdoors','CT-Spawn-3 B Doors Smoke',[-351.71,1727.63,28.79],'de_ancient','CT'),sybz:1,usage_count_3m:306};
    reset([elbow,bdoors]);
    state.map='de_ancient';state.team='CT';state.roundPhase='freezetime';
    state.heldItem='smoke';state.inventory=['smoke'];
    state.stationRadar={maps:{de_ancient:{CT:{plans:{
        elbow:{utility:'smoke',setpos:[-352.49,1726.20,28.69]},
        bdoors:{utility:'smoke',setpos:[-351.71,1727.63,28.79]}
    }}}}};
    state.radar={valid:true,map:'de_ancient',team:'CT',freeze_spawn:{slot:3,x:-352.0,y:1727.0,binding_radius:25,generation:'g3'}};
    const picked=autoPick(state.radar,'smoke',visiblePlans(),state.stationRadar,'de_ancient','CT',200,['smoke'],'freezetime');
    assert.equal(picked?.id,'elbow');
    assert.equal(picked?._stationPlanCount,2);
    assert.equal(picked?._stationPlanIndex,1);
    state.selected='elbow';state.pending=null;
    const next=cycleStationPlan();
    assert.equal(next?.id,'bdoors');
});
check('后端清空 actual_plan_id 后自动推荐立即重选而不卡在未启用状态',()=>{
    const elbow={...pin('elbow','CT-Spawn-3 Elbow Smoke',[-352.49,1726.20,28.69],'de_ancient','CT'),sybz:1,usage_count_3m:564};
    reset([elbow]);
    state.map='de_ancient';state.team='CT';state.roundPhase='freezetime';state.serviceGeneration='gen1';
    state.heldItem='smoke';state.inventory=['smoke'];state.selected='elbow';state.pending=null;
    state.stationRadar={maps:{de_ancient:{CT:{plans:{elbow:{utility:'smoke',setpos:[-352.49,1726.20,28.69]}}}}}};
    state.radar={valid:true,map:'de_ancient',team:'CT',freeze_spawn:{slot:3,x:-352.0,y:1727.0,binding_radius:25,generation:'g3'}};
    applySelection({generation:'gen1',actual_plan_id:'',guidance:{state:'hidden',plan_id:'',message:''}});
    assert.equal(state.pending?.planId,'elbow');
});
check('实际 OBS 菜单六个选项为同名单选，默认自动',()=>{
    const radios=[...html.matchAll(/<input type="radio" name="radar-color" value="(\w+)"/g)];
    assert.deepEqual(radios.map(m=>m[1]),['auto','yellow','blue','green','orange','purple']);
    assert.ok(html.includes('我的雷达颜色'));
    const fresh=createPage();
    assert.equal(fresh.menu.state.radarColor,'auto');
});
check('切色立即撤销旧号位、待用方案和 HUD，等待辅机回读',()=>{
    const fresh=createPage();
    const {state,applyContext}=fresh.menu;
    applyContext(contextBody({generation:'before',radar_self_color:'auto'}),100);
    state.radar={freeze_spawn:{slot:6,generation:'1'}};
    state.selected='t6';state.pending={planId:'t6',requestId:'5'};
    state.lastAutoHud={plan_id:'t6',confirmed_spawn:'T6'};state.stationCyclePick={key:'old'};
    fresh.nodes.get('radar-color').listeners.change({target:{value:'green'}});
    const request=fresh.requests.find(q=>q.url==='/radar/self-color.json');
    assert.deepEqual(JSON.parse(request.body),{color:'green',generation:'before'});
    assert.equal(state.radar,null);assert.equal(state.lastAutoHud,null);
    assert.equal(state.pending,null);assert.equal(state.selected,null);assert.equal(state.stationCyclePick,null);
    assert.ok(state.colorSaving);
    fresh.menu.applySelection({generation:'before',actual_plan_id:'t6'});
    assert.equal(state.selected,null);
});
check('重开菜单、重启、换图、重连和恢复自动以后以辅机回读为准',()=>{
    const storage=createStorage();
    for(const color of ['yellow','blue','green','orange','purple','auto']){
        const fresh=createPage(storage);
        const {state,applyContext}=fresh.menu;
        applyContext(contextBody({generation:'g1',radar_self_color:color}),100);
        assert.equal(state.radarColor,color);
        assert.equal(fresh.nodes.get('radar-color-'+color).checked,true);
        applyContext({valid:false,generation:'g2',radar_self_color:color},100);
        assert.equal(state.radarColor,color);
        applyContext(contextBody({map:'de_ancient',team:'CT',generation:'g3',radar_self_color:color}),100);
        assert.equal(state.radarColor,color);
        assert.ok(!fresh.requests.some(q=>q.url==='/radar/self-color.json'));
    }
});
check('手选遮挡时不从旧实测或缓存回填推荐',()=>{
    const fresh=createPage();
    const {state,applyContext,maybeAutoSelect}=fresh.menu;
    applyContext(contextBody({radar_self_color:'green',round_phase:'freezetime'}),100);
    state.lastAutoHud={plan_id:'blue',position_distance:1};state.lastAutoAt=100;
    state.radar={valid:false,freeze_spawn:{slot:0}};
    maybeAutoSelect();
    const hud=JSON.parse(fresh.requests.filter(q=>q.url==='/auto-hud.json').at(-1).body);
    assert.equal(hud.matched,false);assert.equal(hud.position_pending,true);
    assert.equal(hud.plan_id,'');assert.equal(hud.generation,'1');
});
check('手选冻结期有本人圆盘确认即可推荐，完全遮挡、迟到帧和恢复须分别处理',()=>{
    const fresh=createPage();
    const {state,applyContext,maybeAutoSelect}=fresh.menu;
    state.plans=[pin('t4','T4 VIP烟',[1216,-211,0]),pin('t6','T6 VIP烟',[1216,-115,0])];
    applyContext(contextBody({radar_self_color:'green',radar_color_generation:'3',round_phase:'freezetime'}),100);
    const current={self_color:'green',self_color_generation:'3',map:'de_mirage',team:'T',
        valid:false,age_ms:22,freeze_spawn:{slot:4,x:1216,y:-211,generation:'55'}};
    const hud=()=>JSON.parse(fresh.requests.filter(q=>q.url==='/auto-hud.json').at(-1).body);
    state.radar=current;maybeAutoSelect();
    assert.equal(hud().plan_id,'t4');assert.equal(hud().confirmed_spawn,'T4');
    assert.equal(hud().position_distance,null);
    state.radar={...current,freeze_spawn:{slot:0}};maybeAutoSelect();
    assert.equal(hud().position_pending,true);assert.equal(hud().matched,false);
    vm.runInNewContext("renderRadar({valid:true,self_color:'blue',self_color_generation:'2',freeze_spawn:{slot:6}})",fresh.context);
    vm.runInNewContext("renderRadar({valid:true,self_color:'green',self_color_generation:'1',freeze_spawn:{slot:6}})",fresh.context);
    assert.equal(state.radar.freeze_spawn.slot,0);
    state.radar={...current,freeze_spawn:{...current.freeze_spawn,generation:'56'}};maybeAutoSelect();
    assert.equal(hud().spawn_generation,'56');assert.equal(hud().plan_id,'t4');
    state.roundPhase='live';maybeAutoSelect();
    assert.equal(hud().position_pending,true);assert.equal(hud().matched,false);
});
check('手选非对局阶段或冻结期已有有效实测位置时不误挂待确认',()=>{
    const fresh=createPage();
    const {state,applyContext,maybeAutoSelect}=fresh.menu;
    const hud=()=>JSON.parse(fresh.requests.filter(q=>q.url==='/auto-hud.json').at(-1).body);
    applyContext(contextBody({radar_self_color:'yellow',radar_color_generation:'1',round_phase:'unknown'}),100);
    state.radar={self_color:'yellow',self_color_generation:'1',valid:false,freeze_spawn:{slot:0}};
    maybeAutoSelect();
    assert.notEqual(hud().position_pending,true);
    applyContext(contextBody({radar_self_color:'yellow',radar_color_generation:'1',round_phase:'over'}),100);
    maybeAutoSelect();
    assert.notEqual(hud().position_pending,true);
    applyContext(contextBody({radar_self_color:'yellow',radar_color_generation:'1',round_phase:'freezetime'}),100);
    state.radar={self_color:'yellow',self_color_generation:'1',map:'de_mirage',team:'T',
        valid:true,x:100,y:200,freeze_spawn:{slot:0}};
    maybeAutoSelect();
    assert.notEqual(hud().position_pending,true);
    state.radar={self_color:'yellow',self_color_generation:'1',map:'de_mirage',team:'T',
        valid:false,freeze_spawn:{slot:0}};
    maybeAutoSelect();
    assert.equal(hud().position_pending,true);
});
if(failures){console.error(`OBS道具菜单真实JS专项失败：${failures}/${checks}`);process.exitCode=1;}
else console.log(`OBS道具菜单真实JS专项通过：${checks}/${checks}`);
