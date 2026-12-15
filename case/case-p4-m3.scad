// Case "sanduíche" laterais abertas — Guition JC-ESP32P4-M3-DEV (PCB 62 x 92 mm)
// Furos medidos na placa; confira na sua antes de imprimir.
// Origem = canto inferior esquerdo da placa (lado do RJ45/USB-C embaixo, barra de pinos em cima).
part = "base";          // "base" | "tampa" | "montagem"
pcb  = [62, 92, 1.6];
holes = [[3.3, 26], [58.7, 26], [3.3, 88.5], [58.7, 88.5]];   // retângulo 55,4 x 62,5 mm
margem = 3;             // folga da placa até a borda do case
esp    = 2.4;           // espessura das chapas
alt_base  = 5;          // espaço sob a placa (pinos THT)
alt_tampa = 16;         // espaço acima da placa (RJ45 ~14 mm)
d_col = 7;  furo_rosca = 2.6;  furo_passa = 3.4;   // M3 autoatarraxante
raio = 4;
$fn = 48;
L = pcb[0] + 2*margem;  C = pcb[1] + 2*margem;

module chapa() {
  difference() {
    translate([-margem, -margem, 0]) linear_extrude(esp)
      offset(r=raio) offset(delta=-raio) square([L, C]);
    // janelas de ventilação (deixa moldura e cruz no meio)
    for (x=[8, 33]) for (y=[10, 50]) translate([x, y, -1])
      linear_extrude(esp+2) offset(r=3) offset(delta=-3) square([21, 32]);
  }
}
module base() {
  difference() {
    union() {
      chapa();
      for (h=holes) translate([h[0], h[1], 0]) cylinder(d=d_col, h=esp+alt_base);
    }
    for (h=holes) translate([h[0], h[1], 1]) cylinder(d=furo_rosca, h=50);
  }
}
module tampa() {   // impressa de cabeça para baixo: colunas para cima
  difference() {
    union() {
      chapa();
      for (h=holes) translate([h[0], h[1], 0]) cylinder(d=d_col, h=esp+alt_tampa);
    }
    for (h=holes) translate([h[0], h[1], -1]) cylinder(d=furo_passa, h=50);
    for (h=holes) translate([h[0], h[1], -0.01]) cylinder(d=6, h=2);   // assento da cabeça
  }
}
if (part=="base") base();
if (part=="tampa") tampa();
if (part=="montagem") {
  color("dimgray") base();
  color("darkgreen") translate([0,0,esp+alt_base]) cube(pcb);
  color("dimgray") translate([0,0,esp+alt_base+pcb[2]+alt_tampa+esp]) mirror([0,0,1]) tampa();
}
