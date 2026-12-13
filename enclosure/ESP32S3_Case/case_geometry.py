"""Shared millimetre geometry plan; no Fusion or third-party imports required.

Layout X goes right, layout Y goes down, PCB top-left is (0, 0).
Solid contours convert layout Y to CAD -Y; CAD Z points upwards.
The same constructive geometry is used by Fusion and the mesh verifier.
"""
import json
import math
from pathlib import Path


DEFAULTS = {
    'pcb_thickness': 1.6,
    'bottom_thickness': 2.0,
    'bottom_pin_clearance': 4.0,
    'pcb_fit_clearance': 0.25,
    'pcb_edge_stop_above_board': 0.4,
    'pcb_top_stop_width': 4.0,
    'pcb_top_stop_depth': 5.0,
    'outer_margin': 6.0,
    'wall': 2.0,
    'lid_thickness': 2.0,
    'corner_radius': 4.0,
    'low_cover_clearance_above_pcb': 7.0,
    'pcb_capture_clearance': 0.35,
    'module_xy_clearance': 0.5,
    'core_antenna_clearance': 2.0,
    'core_shield_relief_depth': 0.6,
    'screen_size': [35.0, 56.0],
    'screen_header_to_near_edge': 2.5,
    'screen_x_offset': 0.0,
    'screen_pcb_gap': 11.0,
    'screen_pcb_thickness': 1.6,
    'screen_lcd_height': 3.3,
    'screen_window_size': [34.0, 46.0],
    'screen_window_from_far_edge': 6.0,
    'screen_window_x_offset': 0.0,
    'support_gap': 0.4,
    'core_pcb_gap': 11.0,
    'core_pcb_thickness': 1.6,
    'core_component_height': 3.3,
    'antenna_above_core_pcb': 0.6,
    'antenna_support_width': 1.2,
    'microphone_pcb_gap': 11.0,
    'microphone_pcb_thickness': 1.6,
    'microphone_body_diameter': 15.0,
    'microphone_access_diameter': 21.0,
    'amplifier_size': [20.0, 20.4],
    'amplifier_pcb_gap': 11.0,
    'amplifier_pcb_thickness': 1.6,
    'amplifier_terminal_height': 7.0,
    'roof_clearance': 1.0,
    'snap_wall_clearance': 0.25,
    'snap_hook_reach': 0.60,
    'snap_vertical_clearance': 0.10,
    'speaker_extension_center_x': 62.0,
    'speaker_extension_width': 84.0,
    'speaker_extension_length': 36.0,
    # Photo/ruler estimates: 67 x 30 body, 61 x 24 hole centres.
    # Thickness cannot be measured from the two front photos and is visual only.
    'speaker_body_size': [67.0, 30.0, 8.0],
    'speaker_mount_pitch': [61.0, 24.0],
    'speaker_mount_slot': [6.0, 5.2],
    'usb_c_supply_opening': [16.0, 9.0],
    'usb_a_opening': [20.0, 12.0],
    'show_reference_components': True,
    'export_stl_from_fusion': True,
    'export_step_from_fusion': False,
    'add_fit_gauge': True,
}


def load_config(folder):
    folder = Path(folder)
    config = dict(DEFAULTS)
    path = folder / 'case_config.json'
    if path.exists():
        supplied = json.loads(path.read_text(encoding='utf-8-sig'))
        unknown = set(supplied) - set(DEFAULTS)
        if unknown:
            raise ValueError('Unknown case parameters: ' + ', '.join(sorted(unknown)))
        config.update(supplied)
    layout = json.loads((folder/'board_layout.json').read_text(encoding='utf-8'))
    return config, layout


def rect(x0, y0, x1, y1, radius=0):
    if x1 <= x0 or y1 <= y0:
        raise ValueError('Invalid rectangle dimensions')
    return {'kind':'rect', 'bounds':[x0, y0, x1, y1], 'radius':radius}


def circle(x, y, diameter):
    return {'kind':'circle', 'center':[x,y], 'diameter':diameter}


def expand(bounds, amount):
    x0,y0,x1,y1 = bounds
    return [x0-amount,y0-amount,x1+amount,y1+amount]


def contour_mm(shape, quarter_segments=12):
    """Return counter-clockwise XY points in actual CAD coordinates, in mm."""
    if shape['kind'] == 'circle':
        cx,cy = shape['center']; radius = shape['diameter']/2
        return [(cx+radius*math.cos(2*math.pi*i/64), -cy+radius*math.sin(2*math.pi*i/64)) for i in range(64)]
    l,t,r,b = shape['bounds']; low,high = -b,-t
    radius = min(shape.get('radius',0),(r-l)/2,(b-t)/2)
    if radius <= 0:
        return [(l,low),(r,low),(r,high),(l,high)]
    points = []
    for cx,cy,start in [(r-radius,low+radius,-90),(r-radius,high-radius,0),
                         (l+radius,high-radius,90),(l+radius,low+radius,180)]:
        for i in range(quarter_segments+1):
            angle = math.radians(start+90*i/quarter_segments)
            points.append((cx+radius*math.cos(angle),cy+radius*math.sin(angle)))
    return points


def build_plan(config, layout):
    c = config
    for key in ['pcb_thickness','bottom_thickness','bottom_pin_clearance','wall','lid_thickness',
                'screen_pcb_gap','core_pcb_gap','microphone_pcb_gap',
                'pcb_fit_clearance','pcb_top_stop_width','pcb_top_stop_depth',
                'snap_wall_clearance','snap_hook_reach','snap_vertical_clearance',
                'speaker_extension_width','speaker_extension_length',
                'core_antenna_clearance']:
        if c[key] <= 0:
            raise ValueError(key+' must be positive')
    if c['pcb_edge_stop_above_board'] < 0:
        raise ValueError('pcb_edge_stop_above_board must be nonnegative')
    if c['pcb_fit_clearance'] >= c['outer_margin']-c['wall']:
        raise ValueError('pcb_fit_clearance is wider than the available side gap')
    if c['pcb_top_stop_depth'] <= c['pcb_fit_clearance']:
        raise ValueError('pcb_top_stop_depth must exceed pcb_fit_clearance')
    if not .2 <= c['pcb_capture_clearance'] <= .8:
        raise ValueError('pcb_capture_clearance must allow for PCB and print tolerances')
    if not .45 <= c['snap_hook_reach'] <= .75:
        raise ValueError('snap_hook_reach must be between 0.45 and 0.75 mm')
    if not .05 <= c['snap_vertical_clearance'] <= .3:
        raise ValueError('snap_vertical_clearance must be between 0.05 and 0.3 mm')
    if not 0 <= c['core_shield_relief_depth'] <= c['lid_thickness']-.8:
        raise ValueError('core_shield_relief_depth must leave at least 0.8mm roof')
    if len(c['speaker_body_size']) != 3 or any(v <= 0 for v in c['speaker_body_size']):
        raise ValueError('speaker_body_size must be [width, depth, thickness] in mm')
    if len(c['speaker_mount_pitch']) != 2 or any(v <= 0 for v in c['speaker_mount_pitch']):
        raise ValueError('speaker_mount_pitch must be [X, Y] in mm')
    if len(c['speaker_mount_slot']) != 2 or any(v < 3.4 for v in c['speaker_mount_slot']):
        raise ValueError('speaker_mount_slot must clear an M3 fastener')
    w,h = layout['pcb_size']
    points = layout['points']
    board_bottom = c['bottom_thickness']+c['bottom_pin_clearance']
    board_top = board_bottom+c['pcb_thickness']
    seam = board_top+c['low_cover_clearance_above_pcb']
    sw,sh = c['screen_size']
    screen_cx = points['J4'][0]+c['screen_x_offset']
    screen_near_y = points['J4'][1]+c['screen_header_to_near_edge']
    screen = [screen_cx-sw/2,screen_near_y-sh,screen_cx+sw/2,screen_near_y]
    left_row,right_row = points['J1'],points['J2']
    core = [left_row[0]-1.27,left_row[1]-1.905,right_row[0]+1.27,left_row[1]-1.905+57.15]
    core_cx = (core[0]+core[2])/2
    antenna = [core_cx-9.0,core[1]-6.23,core_cx+9.0,core[1]+1.0]
    ampw,amph = c['amplifier_size']
    amp_cx = points['J6'][0]
    amp = [amp_cx-ampw/2,points['J6'][1]-2.5,amp_cx+ampw/2,points['J6'][1]-2.5+amph]
    mic_cx = (points['J51'][0]+points['J52'][0])/2
    mic_cy = (points['J51'][1]+points['J52'][1])/2
    margin,wall = c['outer_margin'],c['wall']
    top = min(screen[1],antenna[1],amp[1])-margin
    outer = [-margin,top,w+margin,h+margin]
    inner = expand(outer,-wall)
    radius = c['corner_radius']
    eps = .05
    bottom_ops,lid_ops,references = [],[],[]

    def op(seq,mode,name,shape,z0,z1):
        if z1 <= z0:
            raise ValueError('Invalid height in '+name)
        seq.append({'op':mode,'name':name,'shape':shape,'z0':z0,'z1':z1})
    def add(seq,name,shape,z0,z1): op(seq,'add',name,shape,z0,z1)
    def cut(seq,name,shape,z0,z1): op(seq,'cut',name,shape,z0,z1)
    def reference(name,shape,z0,z1,color):
        references.append({'name':name,'shape':shape,'z0':z0,'z1':z1,'color':color})

    add(bottom_ops,'Bottom_outer',rect(*outer,radius),0,seam)
    cut(bottom_ops,'Bottom_cavity',rect(*inner,max(.5,radius-wall)),c['bottom_thickness'],seam+eps)

    # Short edge saddles avoid the connector pins and the USB-C metal fixing legs.
    saddles = [rect(0,8,1.5,16),rect(0,84,1.5,92),
               rect(w-1.5,54,w,62),rect(w-1.5,93,w,99),
               rect(6,h-1.5,14,h),rect(82,h-1.5,90,h)]
    for i,shape in enumerate(saddles):
        add(bottom_ops,'PCB_edge_saddle_'+str(i+1),shape,c['bottom_thickness']-eps,board_bottom)

    # The six saddles carry the PCB at Z=board_bottom, leaving the middle of
    # its underside empty for through-hole solder tails.  These side stops
    # close the former 4 mm wall gap while remaining outside the PCB outline.
    fit = c['pcb_fit_clearance']
    stop_top = board_top+c['pcb_edge_stop_above_board']
    edge_stops = [rect(inner[0]-eps,8,-fit,16),
                  rect(inner[0]-eps,84,-fit,92),
                  rect(w+fit,54,inner[2]+eps,62),
                  rect(w+fit,93,inner[2]+eps,99),
                  rect(6,h+fit,14,inner[3]+eps),
                  rect(82,h+fit,90,inner[3]+eps)]
    for i,shape in enumerate(edge_stops):
        add(bottom_ops,'PCB_perimeter_stop_'+str(i+1),shape,
            c['bottom_thickness']-eps,stop_top)

    screen_under = board_top+c['screen_pcb_gap']
    screen_pcb_top = screen_under+c['screen_pcb_thickness']
    screen_top = screen_pcb_top+c['screen_lcd_height']+c['roof_clearance']+c['lid_thickness']
    core_under = board_top+c['core_pcb_gap']
    core_pcb_top = core_under+c['core_pcb_thickness']
    core_top = core_pcb_top+c['core_component_height']+c['roof_clearance']+c['lid_thickness']
    antenna_under = core_pcb_top+c['antenna_above_core_pcb']
    mic_under = board_top+c['microphone_pcb_gap']
    amp_under = board_top+c['amplifier_pcb_gap']
    # A level roof matches the screen/core clearance.  The amplifier plug is
    # exposed through its own opening rather than raising the entire cover.
    flat_top = max(screen_top,core_top)
    roof_under = flat_top-c['lid_thickness']
    screen_supports = [rect(screen[0]+.4,screen[1]+1.2,screen[0]+3.6,screen[1]+6.0),
                       rect(screen[2]-3.6,screen[1]+1.2,screen[2]-.4,screen[1]+6.0)]
    for i,shape in enumerate(screen_supports):
        add(bottom_ops,'TFT_free_end_support_'+str(i+1),shape,c['bottom_thickness']-eps,screen_under-c['support_gap'])
    # Former antenna pillars now stop at the carrier PCB edge.  Their top is
    # only 0.4 mm above the PCB; the Wi-Fi antenna remains well above them.
    antenna_centers = [antenna[0]+.1+c['antenna_support_width']/2,
                       antenna[2]-.1-c['antenna_support_width']/2]
    top_stops = [rect(x-c['pcb_top_stop_width']/2,-c['pcb_top_stop_depth'],
                      x+c['pcb_top_stop_width']/2,-fit) for x in antenna_centers]
    for i,shape in enumerate(top_stops):
        add(bottom_ops,'PCB_top_edge_stop_'+str(i+1),shape,
            c['bottom_thickness']-eps,stop_top)

    for i in range(4):
        cut(bottom_ops,'Bottom_vent_'+str(i+1),rect(57+i*5,73,59+i*5,88, .6),-.1,c['bottom_thickness']+.1)

    add(lid_ops,'Main_flat_lid_shell',rect(*outer,radius),seam,flat_top)
    cut(lid_ops,'Hollow_underside',rect(*inner,max(.5,radius-wall)),seam-eps,roof_under)
    # The photographed speaker measures about 67 x 30 mm on its two rulers.
    # Its four ear holes form an approximately 61 x 24 mm rectangle.  Slots
    # allow for perspective and ruler-reading error without moving the PCB.
    speaker_w,speaker_d,speaker_t = c['speaker_body_size']
    sx = c['speaker_extension_center_x']
    sy = outer[1]-c['speaker_extension_length']/2
    extension = [sx-c['speaker_extension_width']/2,
                 outer[1]-c['speaker_extension_length'],
                 sx+c['speaker_extension_width']/2,outer[1]+2.0]
    speaker = [sx-speaker_w/2,sy-speaker_d/2,
               sx+speaker_w/2,sy+speaker_d/2]
    if extension[0] < outer[0] or extension[2] > outer[2]:
        raise ValueError('Speaker extension would change the proven case width')
    if speaker_w+14 > c['speaker_extension_width']:
        raise ValueError('Speaker does not fit extension width with mounting margins')
    if speaker_d+6 > c['speaker_extension_length']:
        raise ValueError('Speaker does not fit extension length')
    pitch_x,pitch_y = c['speaker_mount_pitch']
    slot_w,slot_h = c['speaker_mount_slot']
    if pitch_x >= speaker_w or pitch_y >= speaker_d:
        raise ValueError('Speaker mounting pitch must lie inside speaker frame')
    if pitch_x+slot_w+10 > c['speaker_extension_width'] or pitch_y+slot_h+6 > c['speaker_extension_length']:
        raise ValueError('Speaker mounting slots would be too close to extension edges')
    speaker_body_top = roof_under-.15
    speaker_body_bottom = speaker_body_top-speaker_t
    add(lid_ops,'Speaker_upper_extension_plate',rect(*extension,3.0),roof_under,flat_top)
    # Reinforce the cantilever outside the original case top wall.
    add(lid_ops,'Speaker_extension_left_rib',
        rect(extension[0]+3.0,extension[1]+4.0,extension[0]+5.0,outer[1]-.2),
        roof_under-2.2,roof_under+eps)
    # Two right-hand rib lengths leave a path for the speaker's side wires.
    for i,(y0,y1) in enumerate([(extension[1]+4.0,sy-5.0),(sy+5.0,outer[1]-.2)]):
        add(lid_ops,'Speaker_extension_right_rib_'+str(i+1),
            rect(extension[2]-5.0,y0,extension[2]-3.0,y1),roof_under-2.2,roof_under+eps)
    add(lid_ops,'Speaker_extension_front_rib',
        rect(extension[0]+4.0,extension[1]+.4,extension[2]-4.0,extension[1]+1.8),
        roof_under-2.2,roof_under+eps)
    # Straight-through roof openings give a finger clear access to the low
    # carrier switches.  The four indicator LEDs share the large key opening,
    # instead of depending on four small holes with uncertain printed alignment.
    key_window = [8.0,64.2,57.2,83.5]
    led1_extension = [41.8,83.2,49.5,89.5]
    cut(lid_ops,'Keys_four_LEDs_and_PTT_access',rect(*key_window,1.0),seam-eps,flat_top+2*eps)
    cut(lid_ops,'LED1_connected_access',rect(*led1_extension,.7),seam-eps,flat_top+2*eps)
    reset_x,reset_y = points['MCP_RST1']
    mcp_window = [reset_x-9.0,reset_y-7.5,reset_x+8.8,reset_y+8.3]
    cut(lid_ops,'MCP_RST1_direct_access',rect(*mcp_window,1.5),seam-eps,flat_top+2*eps)

    # The main shell has no module-specific walls beside the DevKit.  Cover
    # its shield and bare PCB while exposing only the RF end, RST/BOOT,
    # RGB/status lights and the two USB connectors near the opposite end.
    antenna_open = expand(antenna,c['core_antenna_clearance'])
    buttons_open = [core_cx-.2,20.0,core_cx+10.8,33.0]
    lights_open = [core_cx-10.5,35.0,core_cx+10.5,47.0]
    cut(lid_ops,'Core_antenna_access',rect(*antenna_open,1.0),seam-eps,flat_top+eps)
    cut(lid_ops,'Core_RST_BOOT_buttons_access',rect(*buttons_open,1.0),seam-eps,flat_top+eps)
    cut(lid_ops,'Core_RGB_status_lights_access',rect(*lights_open,1.0),seam-eps,flat_top+eps)
    # A shallow hidden pocket adds headroom above the metal RF shield without
    # creating an exterior step.  At least 0.8 mm of solid roof remains.
    shield_relief = [core_cx-9.8,core[1]+.7,core_cx+9.8,core[1]+22.0]
    if c['core_shield_relief_depth']:
        cut(lid_ops,'Core_shield_underside_relief',rect(*shield_relief,.8),
            roof_under-eps,roof_under+c['core_shield_relief_depth'])
    # Only the tall speaker plug protrudes beyond the flat roof plane.
    amp_plug_open = [amp_cx-6.5,amp[3]-9.0,amp_cx+6.5,amp[3]+1.5]
    cut(lid_ops,'Amplifier_plug_access',rect(*amp_plug_open,1.0),seam-eps,flat_top+eps)
    cut(lid_ops,'TFT_glass_window',rect(screen_cx+c['screen_window_x_offset']-c['screen_window_size'][0]/2,
        screen[1]+c['screen_window_from_far_edge'],screen_cx+c['screen_window_x_offset']+c['screen_window_size'][0]/2,
        screen[1]+c['screen_window_from_far_edge']+c['screen_window_size'][1],.8),seam-eps,flat_top+eps)
    cut(lid_ops,'Microphone_open_acoustic_access',circle(mic_cx,mic_cy,c['microphone_access_diameter']),seam-eps,flat_top+eps)
    # J8 is an unpopulated optional header on the owner's assembled PCB.
    # Its former lower-right roof opening is intentionally closed.  The real
    # amplifier module's white speaker connector remains accessible above.
    # The lid's thin roof carries these downward retainers.  Their tips stop
    # 0.35 mm above bare PCB edge pads; the proven bottom saddles support below.
    extra_retainers = [rect(42,0,46,1.5),rect(0,40,1.5,45),
                       rect(w-1.5,45,w,50),rect(59,h-1.5,64,h)]
    for i,shape in enumerate(saddles+extra_retainers):
        add(lid_ops,'PCB_upper_retainer_'+str(i+1),shape,
            board_top+c['pcb_capture_clearance'],flat_top)
    # Keep the proven bottom windows exactly where they are.  The lid hooks
    # reach farther into each window and span more of its 8 mm length, while
    # retaining a small clearance for FDM printing tolerances.
    latch_centers = [('L',26.0),('L',53.0),('L',72.0),
                     ('R',18.0),('R',67.0),('R',84.0)]
    snap_gap = c['snap_wall_clearance']
    if not .2 <= snap_gap <= .8:
        raise ValueError('snap_wall_clearance must be between 0.2 and 0.8 mm')
    for i,(side,y) in enumerate(latch_centers):
        y0,y1 = y-3.8,y+3.8
        if side == 'L':
            tx0,tx1 = inner[0]+snap_gap,inner[0]+snap_gap+1.4
            window = rect(outer[0]-.1,y-4.0,inner[0]+.1,y+4.0)
        else:
            tx0,tx1 = inner[2]-snap_gap-1.4,inner[2]-snap_gap
            window = rect(inner[2]-.1,y-4.0,outer[2]+.1,y+4.0)
        cut(bottom_ops,'Snap_release_window_'+str(i+1),window,7.7,9.75)
        add(lid_ops,'Snap_flexible_tongue_'+str(i+1),rect(tx0,y0,tx1,y1),8.0,flat_top)
        hook_top = 9.75-c['snap_vertical_clearance']
        for j,(z0,z1,reach) in enumerate([(8.0,8.5,.10),(8.5,9.1,.35),
                                           (9.1,hook_top,c['snap_hook_reach'])]):
            hook = (rect(inner[0]-reach,y0,tx0+.05,y1) if side == 'L' else
                    rect(tx1-.05,y0,inner[2]+reach,y1))
            add(lid_ops,'Snap_hook_'+str(i+1)+'_step_'+str(j+1),hook,z0,z1)

    for i,dy in enumerate([-7.5,-3.75,0.0,3.75,7.5]):
        cut(lid_ops,'Speaker_sound_slot_'+str(i+1),
            rect(sx-18,sy+dy-1.1,sx+18,sy+dy+1.1,1.0),roof_under-eps,flat_top+eps)
    speaker_mount_centers = [(sx+dx*pitch_x/2,sy+dy*pitch_y/2)
                             for dy in [-1,1] for dx in [-1,1]]
    for i,(x,y) in enumerate(speaker_mount_centers):
        cut(lid_ops,'Speaker_M3_mount_slot_'+str(i+1),
            rect(x-slot_w/2,y-slot_h/2,x+slot_w/2,y+slot_h/2,
                 min(slot_w,slot_h)/2-.1),roof_under-eps,flat_top+eps)
    # Feed the two speaker leads through the original shell's upper wall,
    # then along the right hand side towards J8 on the carrier PCB.
    cut(bottom_ops,'Speaker_wire_through_upper_wall',
        rect(91.0,outer[1]-.2,99.0,inner[1]+.2),9.0,14.0)
    cut(lid_ops,'Upper_wall_speaker_wire_feed',
        rect(91.0,outer[1]-.2,99.0,inner[1]+.2),
        speaker_body_bottom+.5,roof_under+eps)

    # Cable overmolds need room, not merely the metal connector cross section.
    sx,sy = points['USB1']; portw,porth = c['usb_c_supply_opening']
    supply_z = board_top+1.8
    supply = (rect(sx-portw/2,sy-5,sx+portw/2,outer[3]+1),supply_z-porth/2,supply_z+porth/2)
    ux,uy = points['J9']; portw,porth = c['usb_a_opening']
    usb_a_z = board_top+4.5
    usb_a = (rect(ux-4,uy-portw/2,outer[2]+1,uy+portw/2),usb_a_z-porth/2,usb_a_z+porth/2)
    # The two core-board USB-C connectors are enclosed; only the carrier
    # power USB-C and the camera USB-A remain accessible from outside.
    ports = [('Supply_USB_C',supply),('Camera_USB_A',usb_a)]
    for name,(shape,z0,z1) in ports:
        cut(bottom_ops,name+'_opening',shape,z0,z1)
        if name == 'Camera_USB_A': cut(lid_ops,name+'_opening',shape,z0,z1)

    reference('PCB_reference',rect(0,0,w,h,2.0),board_bottom,board_top,'#25875a')
    reference('TFT_PCB_reference',rect(*screen),screen_under,screen_pcb_top,'#587fa8')
    reference('TFT_glass_reference',rect(screen[0]+1,screen[1]+6,screen[2]-1,screen[3]-4),screen_pcb_top,screen_pcb_top+c['screen_lcd_height'],'#10222e')
    reference('Core_PCB_reference',rect(*core),core_under,core_pcb_top,'#30343a')
    reference('Core_antenna_reference',rect(*antenna),antenna_under,antenna_under+.8,'#30343a')
    reference('Core_shield_approx',rect(core_cx-8.8,core[1]+1.2,core_cx+8.8,core[1]+20.8),core_pcb_top,core_pcb_top+c['core_component_height'],'#b8bec5')
    for y,name in [(24.0,'Core_RST_approx'),(29.4,'Core_BOOT_approx')]:
        reference(name,rect(core_cx+2.3,y-1.8,core_cx+8.3,y+1.8),core_pcb_top,core_pcb_top+2.5,'#cccccc')
    reference('Core_RGB_approx',rect(core_cx-7.8,36.5,core_cx-2.8,41.5),core_pcb_top,core_pcb_top+1.8,'#f7efe0')
    for x,name in [(core_cx-6.0,'Core_USB_CH343_approx'),(core_cx+6.0,'Core_USB_native_approx')]:
        reference(name,rect(x-4.4,core[3]-5.5,x+4.4,core[3]+.5),core_pcb_top,core_pcb_top+3.0,'#c2c7cc')
    reference('Mic_PCB_reference',circle(mic_cx,mic_cy,c['microphone_body_diameter']),mic_under,mic_under+c['microphone_pcb_thickness'],'#30343a')
    reference('Amplifier_PCB_reference',rect(*amp),amp_under,amp_under+c['amplifier_pcb_thickness'],'#72538e')
    reference('Amplifier_speaker_plug_approx',rect(amp_cx-5,amp[3]-8,amp_cx+5,amp[3]),amp_under+c['amplifier_pcb_thickness'],amp_under+c['amplifier_pcb_thickness']+c['amplifier_terminal_height'],'#eeeeea')
    reference('Speaker_photo_envelope_reference',rect(*speaker),speaker_body_bottom,speaker_body_top,'#383d43')
    for name in ['J1','J2']:
        x,y = points[name]
        reference(name+'_female_header',rect(x-1.25,y-1.27,x+1.25,y+53.34+1.27),board_top,board_top+8.5,'#34373b')
    for name in ['SW4','SW5','SW6','SW7','SW8','SW9','PTT1','MCP_RST1']:
        x,y=points[name]
        reference(name+'_switch',rect(x-3,y-1.75,x+3,y+1.75),board_top,board_top+2.5,'#c7c7c7')
    reference('U9_DIP_reference',rect(points['U9'][0]-18,points['U9'][1]-4.5,points['U9'][0]+18,points['U9'][1]+4.5),board_top,board_top+5.0,'#262a2e')
    reference('C23_reference',circle(*points['C23'],6.3),board_top,board_top+7.7,'#bbbbbb')
    reference('Carrier_USB_C_approx',rect(points['USB1'][0]-4.5,points['USB1'][1]-4,points['USB1'][0]+4.5,points['USB1'][1]+6),board_top,board_top+3.4,'#c2c7cc')
    reference('Carrier_USB_A_approx',rect(points['J9'][0]-1,points['J9'][1]-6.6,w+2,points['J9'][1]+6.6),board_top,board_top+7.0,'#c2c7cc')
    for ref,color in [('LED1','#fff2a1'),('LED2','#81df97'),('LED3','#ee7b7b'),('LED4','#719eea'),('LED5','#eac763')]:
        x,y=points[ref]
        reference(ref+'_approx',rect(x-.8,y-.4,x+.8,y+.4),board_top,board_top+.8,color)

    parts = [{'name':'01_Bottom_Tray','operations':bottom_ops,'color':'#b7c7d4'},
             {'name':'02_Flat_Lid','operations':lid_ops,'color':'#d9e5ed'}]
    if c['add_fit_gauge']:
        gauge = [dict(x) for x in bottom_ops]
        cut(gauge,'Fit_gauge_remove_center',rect(4,4,w-4,h-4,1.5),-.1,c['bottom_thickness']+.1)
        parts.append({'name':'03_Fit_Gauge_optional','operations':gauge,'color':'#b7c7d4','optional':True})
        speaker_gauge = [dict(operation) for operation in lid_ops
                         if operation['name'].startswith('Speaker_')]
        parts.append({'name':'04_Speaker_Fit_Gauge_optional','operations':speaker_gauge,
                      'color':'#d9e5ed','optional':True})
    for thickness in [.5,1.0]:
        parts.append({'name':'TFT_Shim_'+str(thickness).replace('.','p')+'mm','operations':[
            {'op':'add','name':'TFT_support_shim','shape':rect(0,0,3.2,4.8),'z0':0,'z1':thickness}],
            'color':'#edbd76','optional':True})
    dimensions = {'case_size':[outer[2]-outer[0],outer[3]-extension[1],flat_top],
        'pcb_bottom_z':board_bottom,'pcb_top_z':board_top,'lid_seam_z':seam,
        'flat_roof_top_z':flat_top,'flat_roof_underside_z':roof_under,
        'screen_bounds':screen,'core_bounds':core,'antenna_bounds':antenna,'amp_bounds':amp,
        'screen_support_z':screen_under-c['support_gap'],
        'pcb_edge_stop_z':stop_top,'pcb_fit_clearance_per_side':fit,
        'pcb_locating_opening':[w+2*fit,h+2*fit],
        'antenna_clearance_above_stop':antenna_under-stop_top,
        'bottom_pin_clearance':c['bottom_pin_clearance'],
        'screen_pcb_underside_z':screen_under,'core_pcb_underside_z':core_under,
        'screen_window':[screen_cx-c['screen_window_size'][0]/2,screen[1]+c['screen_window_from_far_edge'],*c['screen_window_size']],
        'outer_bounds':outer,'overall_bounds':[outer[0],extension[1],outer[2],outer[3]],
        'base_case_size':[outer[2]-outer[0],outer[3]-outer[1]],
        'speaker_extension_bounds':extension,'speaker_body_bounds':speaker,
        'speaker_body_z':[speaker_body_bottom,speaker_body_top],
        'speaker_mount_pitch':c['speaker_mount_pitch'],
        'speaker_mount_slot':c['speaker_mount_slot'],
        'speaker_mount_centers':speaker_mount_centers,
        'snap_latch_centers':latch_centers,'key_window':key_window,
        'led1_connected_window':led1_extension,'mcp_reset_window':mcp_window,
        'snap_hook_top_z':9.75-c['snap_vertical_clearance'],
        'snap_hook_length_along_window':7.6,
        'core_usb_roof_closed':True,
        'core_usb_cover_clearance_above_reference':roof_under-(core_pcb_top+3.0),
        'screen_upper_retainers_removed':True,
        'core_antenna_access_bounds':antenna_open,
        'core_buttons_access_bounds':buttons_open,
        'core_lights_access_bounds':lights_open,
        'core_shield_relief_bounds':shield_relief,
        'j8_roof_closed':True,'amplifier_plug_access_bounds':amp_plug_open,
        'pcb_upper_retainer_count':len(saddles+extra_retainers)}
    return {'parts':parts,'references':references,'dimensions':dimensions,'ports':[
        {'name':name,'shape':v[0],'z0':v[1],'z1':v[2]} for name,v in ports],
        'config':c,'layout':layout}
