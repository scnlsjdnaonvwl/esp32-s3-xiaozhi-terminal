"""Autodesk Fusion script: carrier enclosure, flat lid and PCB retainers.

Add this entire folder via Utilities > Scripts and Add-Ins > Add from device.
Run inside Fusion, not an ordinary Python console. No pip packages are needed.
Adjust case_config.json and re-run to generate a NEW document each time.
"""
import importlib.util
import json
from pathlib import Path
import sys
import traceback

FOLDER = Path(__file__).resolve().parent


def geometry_module():
    spec = importlib.util.spec_from_file_location('esp32s3_enclosure_geometry', FOLDER/'case_geometry.py')
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def run(context):
    ui = None
    output = FOLDER.parent/'Fusion_export_v9'
    output.mkdir(exist_ok=True)
    log = []
    try:
        import adsk.core
        import adsk.fusion
        app = adsk.core.Application.get()
        ui = app.userInterface
        geo = geometry_module()
        config,layout = geo.load_config(FOLDER)
        plan = geo.build_plan(config,layout)
        doc = app.documents.add(adsk.core.DocumentTypes.FusionDesignDocumentType)
        doc.name = 'ESP32S3_Case_FlatSelective_v9'
        design = adsk.fusion.Design.cast(app.activeProduct)
        if not design:
            raise RuntimeError('Switch to the Fusion Design workspace before running this script.')
        design.designType = adsk.fusion.DesignTypes.ParametricDesignType
        # defaultLengthUnits is read-only; change this document's display units.
        design.unitsManager.distanceDisplayUnits = adsk.fusion.DistanceUnits.MillimeterDistanceUnits
        root = design.rootComponent

        class Builder:
            def __init__(self,component):
                self.component = component
                self.planes = {}
                self.target = None

            def plane(self,z):
                if abs(z) < 1e-9: return self.component.xYConstructionPlane
                key = round(z,6)
                if key not in self.planes:
                    inp = self.component.constructionPlanes.createInput()
                    if not inp.setByOffset(self.component.xYConstructionPlane,
                                          adsk.core.ValueInput.createByReal(z/10.0)):
                        raise RuntimeError('Could not create offset plane at '+str(z)+' mm')
                    result = self.component.constructionPlanes.add(inp)
                    result.name = 'Z_'+str(key)+'mm'
                    result.isLightBulbOn = False
                    self.planes[key] = result
                return self.planes[key]

            def primitive(self,operation):
                shape = operation['shape']
                sketch = self.component.sketches.add(self.plane(operation['z0']))
                sketch.name = operation['name']+'_profile'
                sketch.isComputeDeferred = True
                if shape['kind'] == 'circle':
                    x,y = shape['center']
                    sketch.sketchCurves.sketchCircles.addByCenterRadius(
                        adsk.core.Point3D.create(x/10,-y/10,0),shape['diameter']/20)
                else:
                    pts = geo.contour_mm(shape)
                    lines = sketch.sketchCurves.sketchLines
                    for a,b in zip(pts,pts[1:]+pts[:1]):
                        lines.addByTwoPoints(adsk.core.Point3D.create(a[0]/10,a[1]/10,0),
                                             adsk.core.Point3D.create(b[0]/10,b[1]/10,0))
                sketch.isComputeDeferred = False
                if sketch.profiles.count != 1:
                    raise RuntimeError(operation['name']+': expected one closed sketch profile')
                extrudes = self.component.features.extrudeFeatures
                inp = extrudes.createInput(sketch.profiles.item(0),adsk.fusion.FeatureOperations.NewBodyFeatureOperation)
                extent = adsk.fusion.DistanceExtentDefinition.create(
                    adsk.core.ValueInput.createByReal((operation['z1']-operation['z0'])/10))
                inp.setOneSideExtent(extent,adsk.fusion.ExtentDirections.PositiveExtentDirection)
                feature = extrudes.add(inp)
                feature.name = operation['name']+'_tool'
                sketch.isVisible = False
                if feature.bodies.count != 1:
                    raise RuntimeError(operation['name']+': extrusion did not return one body')
                return feature.bodies.item(0)

            def apply(self,operation):
                log.append(self.component.name+': '+operation['name'])
                tool = self.primitive(operation)
                if self.target is None:
                    if operation['op'] != 'add': raise RuntimeError('First operation must be additive')
                    self.target = tool
                    return
                tools = adsk.core.ObjectCollection.create()
                tools.add(tool)
                combines = self.component.features.combineFeatures
                inp = combines.createInput(self.target,tools)
                inp.operation = (adsk.fusion.FeatureOperations.JoinFeatureOperation if operation['op']=='add'
                                 else adsk.fusion.FeatureOperations.CutFeatureOperation)
                inp.isKeepToolBodies = False
                feature = combines.add(inp)
                if not feature:
                    raise RuntimeError('Combine failed at '+operation['name'])
                feature.name = operation['name']
                if self.component.bRepBodies.count != 1:
                    raise RuntimeError(operation['name']+': result is disconnected; check the adjusted parameters')
                self.target = self.component.bRepBodies.item(0)
                if feature.healthState == adsk.fusion.FeatureHealthStates.ErrorFeatureHealthState:
                    raise RuntimeError(feature.errorOrWarningMessage)

        result_bodies = []
        for part in plan['parts']:
            occurrence = root.occurrences.addNewComponent(adsk.core.Matrix3D.create())
            component = occurrence.component
            component.name = part['name']
            builder = Builder(component)
            for operation in part['operations']:
                builder.apply(operation)
            builder.target.name = part['name']
            component.attributes.add('ESP32S3_Case','units','millimetres')
            occurrence.isLightBulbOn = not part.get('optional',False)
            result_bodies.append((part,component,builder.target))
            adsk.doEvents()

        if config['show_reference_components']:
            occurrence = root.occurrences.addNewComponent(adsk.core.Matrix3D.create())
            occurrence.component.name = 'REFERENCE_ONLY_Do_not_print'
            builder = Builder(occurrence.component)
            for ref in plan['references']:
                body = builder.primitive(ref)
                body.name = ref['name']
            occurrence.component.attributes.add('ESP32S3_Case','warning','Reference electronics: approximate Z, do not print')

        if config['export_stl_from_fusion']:
            for part,component,body in result_bodies:
                options = design.exportManager.createSTLExportOptions(body)
                options.filename = str(output/(part['name']+'.stl'))
                options.isBinaryFormat = True
                options.sendToPrintUtility = False
                options.meshRefinement = adsk.fusion.MeshRefinementSettings.MeshRefinementHigh
                options.unitType = adsk.fusion.DistanceUnits.MillimeterDistanceUnits
                if not design.exportManager.execute(options):
                    raise RuntimeError('STL export failed for '+part['name'])
        if config['export_step_from_fusion']:
            # Export only printable components, never the reference electronics.
            for part,component,body in result_bodies:
                options = design.exportManager.createSTEPExportOptions(str(output/(part['name']+'.step')),component)
                if not design.exportManager.execute(options):
                    raise RuntimeError('STEP export failed for '+part['name'])
        design.attributes.add('ESP32S3_Case','configuration',json.dumps(config,ensure_ascii=False))
        app.activeViewport.fit()
        (output/'fusion_run_success.json').write_text(json.dumps({'completed':True,
            'pcb_source_sha256':layout['source_sha256'],'dimensions_mm':plan['dimensions'],
            'operations':log},ensure_ascii=False,indent=2),encoding='utf-8')
        ui.messageBox('外壳模型已生成。\n\n01：沿用已试装底壳；02：平顶上盖；03：可选试装底座；04：可选喇叭孔位试装块。\n底壳与上版完全相同，只需重新打印上盖。核心板两个 USB-C 上方已经封平，底板供电 Type-C 和摄像头 USB-A 仍可使用。底板按键、五个 LED 和 MCP_RST1 为直通镂空，屏幕上方没有压柱。六个上盖卡舌的钩子已适度加深并加长；若试装过紧，可在 case_config.json 调整 snap_hook_reach。\n喇叭四个 M3 长孔安装时需使用外径约 10 mm 的平垫圈。REFERENCE_ONLY 是电子模块参考，勿打印。\nSTL 输出：'+str(output))
    except Exception:
        report = traceback.format_exc()
        (output/'fusion_run_error.txt').write_text('\n'.join(log)+'\n\n'+report,encoding='utf-8')
        if ui: ui.messageBox('建模失败。已保留新文档中的部分特征。\n\n'+report+'\n日志：'+str(output/'fusion_run_error.txt'))
        else: raise


def stop(context):
    pass


if __name__ == '__main__':
    raise SystemExit('请在 Fusion 360 的“脚本和附加模块”中运行此脚本。')
